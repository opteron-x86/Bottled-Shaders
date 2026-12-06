#include "GpuTree3DManager.h"

#include <DirectXTex.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "streamlod/OctahedralMath.h"
#include "streamlod/PathUtf8.h"

namespace streamlod::adapter
{
namespace
{
constexpr std::uint32_t kTree3DDdcFormatVersion = 2u; // v2: merges same-material submeshes per tree NIF
constexpr std::uint32_t kFinalizeGroupSize = 64u;
constexpr std::size_t kMaxUploadQueueDepth = 8u;
constexpr std::size_t kMaxMergedSubmeshVertices = 500000u;
constexpr std::size_t kMaxMergedSubmeshIndices = 1500000u;

[[nodiscard]] bool NearlyEqual(float a, float b) noexcept
{
	return std::abs(a - b) <= 1e-4f;
}

[[nodiscard]] bool CanMergeSubmeshMaterial(
	const SimplifiedTreeSubmeshAsset& a,
	const SimplifiedTreeSubmeshAsset& b) noexcept
{
	return a.materialFlags == b.materialFlags &&
	       a.diffusePath == b.diffusePath &&
	       a.rmaosPath == b.rmaosPath &&
	       NearlyEqual(a.alphaTestThreshold, b.alphaTestThreshold) &&
	       NearlyEqual(a.colorScale[0], b.colorScale[0]) &&
	       NearlyEqual(a.colorScale[1], b.colorScale[1]) &&
	       NearlyEqual(a.colorScale[2], b.colorScale[2]) &&
	       NearlyEqual(a.roughnessScale, b.roughnessScale) &&
	       NearlyEqual(a.roughnessOffset, b.roughnessOffset);
}

[[nodiscard]] float DistanceSqPointToAabb(const Vec3& p, const Aabb& box) noexcept
{
	const float dx = (p.x < box.min.x) ? (box.min.x - p.x) : ((p.x > box.max.x) ? (p.x - box.max.x) : 0.0f);
	const float dy = (p.y < box.min.y) ? (box.min.y - p.y) : ((p.y > box.max.y) ? (p.y - box.max.y) : 0.0f);
	const float dz = (p.z < box.min.z) ? (box.min.z - p.z) : ((p.z > box.max.z) ? (p.z - box.max.z) : 0.0f);
	return dx * dx + dy * dy + dz * dz;
}

[[nodiscard]] BoundingSphere ComputeTightModelSphere(const NifModel& model) noexcept
{
	if (!model.bounds.IsValid()) {
		return {};
	}
	const Vec3 center = model.bounds.Center();
	float maxDistSq = 0.0f;
	for (const NifSubmesh& sm : model.submeshes) {
		for (const NifVertex& v : sm.vertices) {
			const Vec3 d = v.position - center;
			maxDistSq = std::max(maxDistSq, d.x * d.x + d.y * d.y + d.z * d.z);
		}
	}
	const float radius = maxDistSq > 1e-4f
		? (std::sqrt(maxDistSq) * 1.02f)
		: ComputeFramingSphere(model.bounds).radius;
	return { center, std::max(radius, 1.0f) };
}

[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateClampedSrvFromDdsBytes(
	ID3D11Device* device,
	std::span<const std::uint8_t> ddsBytes,
	std::uint32_t maxDim)
{
	if (!device || ddsBytes.empty()) {
		return nullptr;
	}

	DirectX::TexMetadata meta{};
	DirectX::ScratchImage img;
	if (FAILED(DirectX::LoadFromDDSMemory(
			ddsBytes.data(),
			ddsBytes.size(),
			DirectX::DDS_FLAGS_NONE,
			&meta,
			img))) {
		return nullptr;
	}

	// Zero-recompression mip clamp for 2D single-slice DDS textures: skip top high-res mips
	// down to <= maxDim (e.g. 1024px foliage, 512px bark) to save 4x-16x VRAM!
	const DirectX::Image* uploadImages = img.GetImages();
	std::size_t uploadCount = img.GetImageCount();
	DirectX::TexMetadata uploadMeta = meta;

	if (maxDim >= 64u &&
		meta.dimension == DirectX::TEX_DIMENSION_TEXTURE2D &&
		meta.arraySize == 1u &&
		meta.mipLevels > 1u &&
		uploadCount == meta.mipLevels) {
		std::size_t skip = 0u;
		while (skip + 1u < meta.mipLevels &&
			   (uploadImages[skip].width > maxDim || uploadImages[skip].height > maxDim) &&
			   uploadImages[skip + 1u].width >= 4u &&
			   uploadImages[skip + 1u].height >= 4u) {
			++skip;
		}
		if (skip > 0u) {
			uploadImages += skip;
			uploadCount -= skip;
			uploadMeta.width = uploadImages[0].width;
			uploadMeta.height = uploadImages[0].height;
			uploadMeta.mipLevels = uploadCount;
		}
	}

	// Strip _SRGB (CREATETEX_IGNORE_SRGB) so TruePBR BC7_UNORM_SRGB and vanilla BC7_UNORM
	// textures deliver consistent sRGB texels to Tree3D.hlsl (which linearizes exactly once).
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	if (FAILED(DirectX::CreateShaderResourceViewEx(
			device,
			uploadImages,
			uploadCount,
			uploadMeta,
			D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE,
			0u,
			0u,
			DirectX::CREATETEX_IGNORE_SRGB,
			srv.put()))) {
		return nullptr;
	}
	return srv;
}
} // namespace

GpuTree3DManager::~GpuTree3DManager()
{
	StopWorker();
}

void GpuTree3DManager::SetupResources(const Tree3DConfig& config)
{
	config_ = config;
	// 0 = Unlimited (resident 3D meshes for every unique tree species in the active worldspace, up to 2048).
	config_.maxModels = (config_.maxModels == 0u) ? 2048u : std::clamp(config_.maxModels, 16u, 2048u);
	config_.maxUploadsPerFrame = std::clamp(config_.maxUploadsPerFrame, 1u, 16u);
	config_.targetTriangleRatio = std::clamp(config_.targetTriangleRatio, 0.15f, 1.0f);
	diskCache_ = std::make_unique<DiskCache>(config_.ddcRoot, kTree3DDdcFormatVersion);

	auto* device = globals::d3d::device;
	if (!device) {
		return;
	}

	finalizeParamsCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<FinalizeParamsCB>(),
		"StreamLOD::Tree3DFinalizeParamsCB");
	fallbackDrawParamsCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<Tree3DDrawParamsCB>(),
		"StreamLOD::Tree3DFallbackDrawParamsCB");

	D3D11_FEATURE_DATA_D3D11_OPTIONS d3d11Opts{};
	cbOffsettingSupported_ =
		SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &d3d11Opts, sizeof(d3d11Opts))) &&
		(d3d11Opts.ConstantBufferOffsetting != FALSE);

	if (!fallbackWhiteSRV_) {
		const std::uint32_t whitePixel = 0xFFFFFFFFu;
		D3D11_TEXTURE2D_DESC td{};
		td.Width = 1u;
		td.Height = 1u;
		td.MipLevels = 1u;
		td.ArraySize = 1u;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.SampleDesc.Count = 1u;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA init{ &whitePixel, 4u, 4u };
		winrt::com_ptr<ID3D11Texture2D> tex;
		if (SUCCEEDED(device->CreateTexture2D(&td, &init, tex.put()))) {
			(void)device->CreateShaderResourceView(tex.get(), nullptr, fallbackWhiteSRV_.put());
		}
	}

	initialized_ = (finalizeParamsCB_ != nullptr && fallbackDrawParamsCB_ != nullptr && fallbackWhiteSRV_ != nullptr);
}

void GpuTree3DManager::ClearShaderCache()
{
	if (finalizeCS_) {
		finalizeCS_->Release();
		finalizeCS_ = nullptr;
	}
}

void GpuTree3DManager::StopWorker()
{
	if (worker_.joinable()) {
		worker_.request_stop();
		queueCv_.notify_all();
		worker_.join();
	}
}

void GpuTree3DManager::PauseForCacheClear()
{
	generation_.fetch_add(1u, std::memory_order_acq_rel);
	StopWorker();
	std::scoped_lock lk(queueMutex_);
	prepareQueue_.clear();
	uploadQueue_.clear();
}

void GpuTree3DManager::Release()
{
	StopWorker();
	ClearShaderCache();

	{
		std::scoped_lock lk(queueMutex_);
		prepareQueue_.clear();
		uploadQueue_.clear();
	}
	{
		std::scoped_lock lk(texSeenMutex_);
		knownTextures_.clear();
		inflightTextures_.clear();
	}

	residentSubmeshes_.clear();
	textureCache_.clear();
	bucketsCPU_.clear();
	submeshDescsCPU_.clear();
	submeshDrawParamsCPU_.clear();
	sortedSubmeshOrder_.clear();
	modelToBucket_.clear();
	bucketBounds_.clear();
	bucketVisibleScratch_.clear();

	bucketsBuf_.reset();
	visibleIndicesBuf_.reset();
	modelCountsBuf_.reset();
	submeshDescsBuf_.reset();
	indirectArgsBuf_.reset();
	finalizeParamsCB_.reset();
	submeshDrawParamsBuf_ = nullptr;
	fallbackDrawParamsCB_.reset();
	fallbackWhiteSRV_ = nullptr;

	cbOffsettingSupported_ = false;
	bucketCapacity_ = 0u;
	submeshArgsCapacity_ = 0u;
	submeshDrawParamsCapacity_ = 0u;
	bucketsDirty_ = false;
	submeshDescsDirty_ = false;
	submeshDrawParamsDirty_ = false;
	sortedSubmeshOrderDirty_ = false;
	lastSubmittedDraws_.store(0u, std::memory_order_relaxed);
	initialized_ = false;
}

ID3D11ComputeShader* GpuTree3DManager::GetFinalizeCS()
{
	if (!finalizeCS_) {
		finalizeCS_ = static_cast<ID3D11ComputeShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\FinalizeMesh3DArgs.cs.hlsl", {}, "cs_5_0"));
		if (!finalizeCS_) {
			logger::error("[StreamLOD] Failed to compile FinalizeMesh3DArgs.cs.hlsl");
		}
	}
	return finalizeCS_;
}

bool GpuTree3DManager::AllocatePerWorldspaceBuffers(
	ID3D11Device* device,
	std::uint32_t modelCount,
	std::uint32_t bucketCount,
	std::uint32_t totalVisibleCapacity)
{
	if (!device || modelCount == 0u || bucketCount == 0u || totalVisibleCapacity == 0u) {
		return false;
	}

	bucketsCPU_.assign(modelCount, GpuTree3DModelBucket{});
	bucketsBuf_.reset();
	visibleIndicesBuf_.reset();
	modelCountsBuf_.reset();
	bucketCapacity_ = 0u;

	try {
		// 1. Per-model 3D bucket metadata table (DYNAMIC SRV)
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = modelCount * static_cast<UINT>(sizeof(GpuTree3DModelBucket));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuTree3DModelBucket);
			bucketsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::Tree3DBuckets");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = modelCount;
			bucketsBuf_->CreateSRV(sd);
		}

		// 2. Shared visible instance index pool across all 3D buckets (SRV + UAV)
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = totalVisibleCapacity * static_cast<UINT>(sizeof(std::uint32_t));
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(std::uint32_t);
			visibleIndicesBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::Tree3DVisibleIndices");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = totalVisibleCapacity;
			visibleIndicesBuf_->CreateSRV(sd);

			D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
			ud.Format = DXGI_FORMAT_UNKNOWN;
			ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			ud.Buffer.NumElements = totalVisibleCapacity;
			visibleIndicesBuf_->CreateUAV(ud);
		}

		// 3. Per-bucket atomic visible instance counter (raw ByteAddressBuffer SRV + UAV)
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = bucketCount * static_cast<UINT>(sizeof(std::uint32_t));
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			modelCountsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::Tree3DModelCounts");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_R32_TYPELESS;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
			sd.BufferEx.FirstElement = 0u;
			sd.BufferEx.NumElements = bucketCount;
			sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
			modelCountsBuf_->CreateSRV(sd);

			D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
			ud.Format = DXGI_FORMAT_R32_TYPELESS;
			ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			ud.Buffer.FirstElement = 0u;
			ud.Buffer.NumElements = bucketCount;
			ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			modelCountsBuf_->CreateUAV(ud);
		}
	} catch (...) {
		logger::error("[StreamLOD] Failed to allocate Milestone 1b 3D tree GPU buffers");
		bucketsBuf_.reset();
		visibleIndicesBuf_.reset();
		modelCountsBuf_.reset();
		return false;
	}

	bucketCapacity_ = bucketCount;
	bucketsDirty_ = true;
	return true;
}

bool GpuTree3DManager::EnsureSubmeshArgsBuffers(ID3D11Device* device, std::uint32_t neededSubmeshes)
{
	if (!device || neededSubmeshes == 0u) {
		return false;
	}
	if (neededSubmeshes <= submeshArgsCapacity_ && submeshDescsBuf_ && indirectArgsBuf_) {
		return true;
	}

	const std::uint32_t newCap = std::max<std::uint32_t>(64u, ((neededSubmeshes + 63u) / 64u) * 64u);
	submeshDescsBuf_.reset();
	indirectArgsBuf_.reset();
	submeshArgsCapacity_ = 0u;

	try {
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = newCap * static_cast<UINT>(sizeof(SubmeshArgDesc));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(SubmeshArgDesc);
			submeshDescsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::Tree3DSubmeshDescs");

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = newCap;
			submeshDescsBuf_->CreateSRV(sd);
		}

		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = newCap * 20u; // 5 uints = 20 bytes per DrawIndexedInstancedIndirect
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			indirectArgsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::Tree3DIndirectArgs");

			D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
			ud.Format = DXGI_FORMAT_R32_TYPELESS;
			ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			ud.Buffer.FirstElement = 0u;
			ud.Buffer.NumElements = newCap * 5u;
			ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			indirectArgsBuf_->CreateUAV(ud);
		}
	} catch (...) {
		logger::error("[StreamLOD] Failed to allocate 3D tree indirect-args buffers ({} submeshes)", newCap);
		submeshDescsBuf_.reset();
		indirectArgsBuf_.reset();
		return false;
	}

	submeshArgsCapacity_ = newCap;
	submeshDescsDirty_ = true;
	return true;
}

bool GpuTree3DManager::EnsureSubmeshDrawParamsBuffer(ID3D11Device* device, std::uint32_t neededSubmeshes)
{
	if (!cbOffsettingSupported_ || !device || neededSubmeshes == 0u) {
		return false;
	}
	if (neededSubmeshes <= submeshDrawParamsCapacity_ && submeshDrawParamsBuf_) {
		return true;
	}

	const std::uint32_t newCap = std::max<std::uint32_t>(64u, ((neededSubmeshes + 63u) / 64u) * 64u);
	submeshDrawParamsBuf_ = nullptr;
	submeshDrawParamsCapacity_ = 0u;

	D3D11_BUFFER_DESC cbd{};
	cbd.ByteWidth = newCap * static_cast<UINT>(sizeof(PaddedTree3DDrawParamsSlot));
	cbd.Usage = D3D11_USAGE_DYNAMIC;
	cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	if (FAILED(device->CreateBuffer(&cbd, nullptr, submeshDrawParamsBuf_.put())) || !submeshDrawParamsBuf_) {
		logger::warn("[StreamLOD] M1b Failed to allocate packed CB1 draw-params buffer ({} slots); using dynamic fallback", newCap);
		submeshDrawParamsBuf_ = nullptr;
		return false;
	}
	Util::SetResourceName(submeshDrawParamsBuf_.get(), "StreamLOD::Tree3DSubmeshDrawParamsCB");
	submeshDrawParamsCapacity_ = newCap;
	submeshDrawParamsDirty_ = true;
	return true;
}

void GpuTree3DManager::UploadBucketsBuffer(ID3D11DeviceContext* ctx)
{
	if (!bucketsDirty_ || !ctx || !bucketsBuf_ || bucketsCPU_.empty()) {
		return;
	}
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (SUCCEEDED(ctx->Map(bucketsBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
		std::memcpy(mapped.pData, bucketsCPU_.data(), bucketsCPU_.size() * sizeof(GpuTree3DModelBucket));
		ctx->Unmap(bucketsBuf_->resource.get(), 0u);
		bucketsDirty_ = false;
	}
}

void GpuTree3DManager::UploadSubmeshDescsBuffer(ID3D11DeviceContext* ctx)
{
	if (!submeshDescsDirty_ || !ctx || !submeshDescsBuf_ || submeshDescsCPU_.empty()) {
		return;
	}
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (SUCCEEDED(ctx->Map(submeshDescsBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
		std::memcpy(mapped.pData, submeshDescsCPU_.data(), submeshDescsCPU_.size() * sizeof(SubmeshArgDesc));
		ctx->Unmap(submeshDescsBuf_->resource.get(), 0u);
		submeshDescsDirty_ = false;
	}
}

void GpuTree3DManager::UploadSubmeshDrawParamsBuffer(ID3D11DeviceContext* ctx)
{
	if (!submeshDrawParamsDirty_ || !ctx || !submeshDrawParamsBuf_ || submeshDrawParamsCPU_.empty()) {
		return;
	}
	const std::size_t copyCount = std::min<std::size_t>(submeshDrawParamsCPU_.size(), submeshDrawParamsCapacity_);
	if (copyCount == 0u) {
		return;
	}
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (SUCCEEDED(ctx->Map(submeshDrawParamsBuf_.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
		std::memcpy(mapped.pData, submeshDrawParamsCPU_.data(), copyCount * sizeof(PaddedTree3DDrawParamsSlot));
		ctx->Unmap(submeshDrawParamsBuf_.get(), 0u);
		submeshDrawParamsDirty_ = false;
	}
}

void GpuTree3DManager::RebuildSortedSubmeshOrder()
{
	sortedSubmeshOrder_.clear();
	sortedSubmeshOrder_.reserve(residentSubmeshes_.size());
	for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(residentSubmeshes_.size()); ++i) {
		const ResidentTree3DSubmesh& sub = residentSubmeshes_[i];
		if (sub.vertBuf && sub.idxBuf && sub.indexCount > 0u) {
			sortedSubmeshOrder_.push_back(i);
		}
	}

	std::sort(sortedSubmeshOrder_.begin(), sortedSubmeshOrder_.end(), [this](std::uint32_t a, std::uint32_t b) {
		const ResidentTree3DSubmesh& sa = residentSubmeshes_[a];
		const ResidentTree3DSubmesh& sb = residentSubmeshes_[b];
		const bool alphaA = (sa.materialFlags & TreeMeshMaterialFlags::AlphaTest) != 0u;
		const bool alphaB = (sb.materialFlags & TreeMeshMaterialFlags::AlphaTest) != 0u;
		if (alphaA != alphaB) return !alphaA; // Opaque trunks first (NullPS Z-only), alpha-tested foliage second

		const bool dsA = (sa.materialFlags & TreeMeshMaterialFlags::DoubleSided) != 0u;
		const bool dsB = (sb.materialFlags & TreeMeshMaterialFlags::DoubleSided) != 0u;
		if (dsA != dsB) return !dsA;

		if (sa.diffuseSRV.get() != sb.diffuseSRV.get()) return sa.diffuseSRV.get() < sb.diffuseSRV.get();
		if (sa.rmaosSRV.get() != sb.rmaosSRV.get()) return sa.rmaosSRV.get() < sb.rmaosSRV.get();
		if (sa.bucketIndex != sb.bucketIndex) return sa.bucketIndex < sb.bucketIndex;
		return a < b;
	});

	sortedSubmeshOrderDirty_ = false;
}

void GpuTree3DManager::RecomputeBucketWorldAabb(BucketWorldBounds& bounds) noexcept
{
	if (!bounds.hasInstances || !bounds.rawPosAabb.IsValid()) {
		bounds.valid = false;
		return;
	}

	if (bounds.hasLocalSphere) {
		const float r = std::max(bounds.localSphere.radius, 1.0f);
		const Vec3 c = bounds.localSphere.center;
		const float xyPad = (std::hypot(c.x, c.y) + r) * bounds.maxScale;
		const float zLo = std::min((c.z - r) * bounds.minScale, (c.z - r) * bounds.maxScale);
		const float zHi = std::max((c.z + r) * bounds.minScale, (c.z + r) * bounds.maxScale);
		bounds.worldAabb.min = {
			bounds.rawPosAabb.min.x - xyPad,
			bounds.rawPosAabb.min.y - xyPad,
			bounds.rawPosAabb.min.z + zLo
		};
		bounds.worldAabb.max = {
			bounds.rawPosAabb.max.x + xyPad,
			bounds.rawPosAabb.max.y + xyPad,
			bounds.rawPosAabb.max.z + zHi
		};
	} else {
		const float pad = std::max(bounds.fallbackPad, 256.0f);
		bounds.worldAabb.min = {
			bounds.rawPosAabb.min.x - pad,
			bounds.rawPosAabb.min.y - pad,
			bounds.rawPosAabb.min.z - pad
		};
		bounds.worldAabb.max = {
			bounds.rawPosAabb.max.x + pad,
			bounds.rawPosAabb.max.y + pad,
			bounds.rawPosAabb.max.z + pad
		};
	}
	bounds.valid = bounds.worldAabb.IsValid();
}

void GpuTree3DManager::SetInstanceBounds(std::span<const GpuInstanceData> instances)
{
	if (bucketBounds_.size() != bucketCapacity_) {
		bucketBounds_.assign(bucketCapacity_, BucketWorldBounds{});
	}
	for (BucketWorldBounds& bb : bucketBounds_) {
		bb.rawPosAabb.min = { 0.0f, 0.0f, 0.0f };
		bb.rawPosAabb.max = { 0.0f, 0.0f, 0.0f };
		bb.minScale = 1.0f;
		bb.maxScale = 1.0f;
		bb.fallbackPad = 512.0f;
		bb.hasInstances = false;
		bb.worldAabb.min = { 0.0f, 0.0f, 0.0f };
		bb.worldAabb.max = { 0.0f, 0.0f, 0.0f };
		bb.valid = false;
	}
	if (instances.empty() || modelToBucket_.empty() || bucketBounds_.empty()) {
		return;
	}

	for (const GpuInstanceData& inst : instances) {
		if ((inst.flags & static_cast<std::uint32_t>(InstanceFlags::Active)) == 0u) {
			continue;
		}
		if (inst.modelIndex >= modelToBucket_.size()) {
			continue;
		}
		const std::uint32_t bIdx = modelToBucket_[inst.modelIndex];
		if (bIdx >= bucketBounds_.size()) {
			continue;
		}
		const float s = std::max(inst.scale, 0.01f);
		const Vec3 pos{ inst.posX, inst.posY, inst.posZ };
		BucketWorldBounds& bb = bucketBounds_[bIdx];
		if (!bb.hasInstances) {
			bb.rawPosAabb.min = pos;
			bb.rawPosAabb.max = pos;
			bb.minScale = s;
			bb.maxScale = s;
			bb.fallbackPad = std::max(inst.boundRadius * s, 512.0f);
			bb.hasInstances = true;
		} else {
			bb.rawPosAabb.Expand(pos);
			bb.minScale = std::min(bb.minScale, s);
			bb.maxScale = std::max(bb.maxScale, s);
			bb.fallbackPad = std::max(bb.fallbackPad, inst.boundRadius * s);
		}
	}

	for (BucketWorldBounds& bb : bucketBounds_) {
		RecomputeBucketWorldAabb(bb);
	}
}

bool GpuTree3DManager::BeginWorldspaceModels(
	ID3D11Device* device,
	std::shared_ptr<const VirtualFileSystem> vfs,
	std::shared_ptr<const TruePbrCatalog> pbrCatalog,
	const std::vector<IndexedBaseModel>& allModels,
	const std::vector<std::uint32_t>& activeModelIndices,
	const std::unordered_map<std::uint32_t, std::uint32_t>& modelPlacementCounts,
	const Tree3DConfig& config,
	std::span<const GpuInstanceData> instances)
{
	if (!device || !vfs || allModels.empty() || activeModelIndices.empty()) {
		return false;
	}

	StopWorker();

	config_ = config;
	// 0 = Unlimited (resident 3D meshes for every unique tree species in the active worldspace, up to 2048).
	config_.maxModels = (config_.maxModels == 0u) ? 2048u : std::clamp(config_.maxModels, 16u, 2048u);
	config_.maxUploadsPerFrame = std::clamp(config_.maxUploadsPerFrame, 1u, 16u);
	config_.targetTriangleRatio = std::clamp(config_.targetTriangleRatio, 0.15f, 1.0f);
	diskCache_ = std::make_unique<DiskCache>(config_.ddcRoot, kTree3DDdcFormatVersion);

	if (!initialized_) {
		SetupResources(config_);
		if (!initialized_) {
			return false;
		}
	}

	const std::uint64_t newGen = generation_.fetch_add(1u, std::memory_order_acq_rel) + 1u;

	// Deduplicate by canonical NIF path while keeping descending placement-count order so the
	// top N tree species cover the vast majority of the worldspace's near-ring forests.
	std::unordered_map<std::string, std::size_t> pathToJobIdx;
	std::vector<PrepareJob> jobs;
	std::vector<std::uint32_t> jobPlacementTotals;

	for (const std::uint32_t mIdx : activeModelIndices) {
		if (mIdx >= allModels.size()) continue;
		const IndexedBaseModel& m = allModels[mIdx];
		if (m.modelPath.empty()) continue;

		const auto cntIt = modelPlacementCounts.find(mIdx);
		const std::uint32_t cnt = cntIt != modelPlacementCounts.end() ? cntIt->second : 1u;

		auto [it, inserted] = pathToJobIdx.emplace(m.modelPath, jobs.size());
		if (inserted) {
			if (jobs.size() >= config_.maxModels) {
				pathToJobIdx.erase(it);
				continue;
			}
			PrepareJob pj{};
			pj.generation = newGen;
			pj.bucketIndex = static_cast<std::uint32_t>(jobs.size());
			pj.modelPath = m.modelPath;
			pj.targetModelIndices.push_back(mIdx);
			jobs.push_back(std::move(pj));
			jobPlacementTotals.push_back(cnt);
		} else {
			jobs[it->second].targetModelIndices.push_back(mIdx);
			jobPlacementTotals[it->second] += cnt;
		}
	}

	if (jobs.empty()) {
		return false;
	}

	// Reserve contiguous visible-instance capacity per model bucket in shared Mesh3DVisibleIndices.
	// Allow up to 16,384 visible slots for the most abundant species so unlimited-distance 3D trees never overflow.
	std::uint32_t runningOffset = 0u;
	for (std::size_t i = 0; i < jobs.size(); ++i) {
		const std::uint32_t cap = std::clamp(jobPlacementTotals[i], 64u, 16384u);
		jobs[i].instanceOffset = runningOffset;
		jobs[i].instanceCapacity = cap;
		runningOffset += cap;
	}

	residentSubmeshes_.clear();
	submeshDescsCPU_.clear();
	submeshDrawParamsCPU_.clear();
	sortedSubmeshOrder_.clear();
	submeshDescsDirty_ = true;
	submeshDrawParamsDirty_ = true;
	sortedSubmeshOrderDirty_ = true;
	lastSubmittedDraws_.store(0u, std::memory_order_relaxed);

	// Keep deduplicated GPU textureCache_ warm across worldspace reloads & slider edits!
	if (!AllocatePerWorldspaceBuffers(
			device,
			static_cast<std::uint32_t>(allModels.size()),
			static_cast<std::uint32_t>(jobs.size()),
			runningOffset)) {
		return false;
	}

	modelToBucket_.assign(allModels.size(), 0xFFFFFFFFu);
	for (const PrepareJob& pj : jobs) {
		for (const std::uint32_t mIdx : pj.targetModelIndices) {
			if (mIdx < modelToBucket_.size()) {
				modelToBucket_[mIdx] = pj.bucketIndex;
			}
		}
	}
	bucketBounds_.assign(jobs.size(), BucketWorldBounds{});
	bucketVisibleScratch_.clear();
	if (!instances.empty()) {
		SetInstanceBounds(instances);
	}

	vfs_ = std::move(vfs);
	pbrCatalog_ = std::move(pbrCatalog);

	{
		std::scoped_lock lk(queueMutex_);
		prepareQueue_.clear();
		uploadQueue_.clear();
		for (auto& j : jobs) {
			prepareQueue_.push_back(std::move(j));
		}
	}
	{
		std::scoped_lock lk(texSeenMutex_);
		inflightTextures_.clear();
	}

	totalModelsQueued_.store(static_cast<std::uint32_t>(jobs.size()), std::memory_order_relaxed);
	residentModels_.store(0u, std::memory_order_relaxed);
	totalTriangles_.store(0u, std::memory_order_relaxed);
	cacheHits_.store(0u, std::memory_order_relaxed);
	simplifiedOnCpu_.store(0u, std::memory_order_relaxed);
	skippedSmall_.store(0u, std::memory_order_relaxed);

	worker_ = std::jthread([this](std::stop_token st) { WorkerLoop(st); });
	logger::info(
		"[StreamLOD] Milestone 1b 3D tree manager queued {} unique models (visible pool={} slots, targetRatio={:.0f}%)",
		jobs.size(),
		runningOffset,
		config_.targetTriangleRatio * 100.0f);
	return true;
}

void GpuTree3DManager::WorkerLoop(std::stop_token st)
{
	while (!st.stop_requested()) {
		PrepareJob job{};
		{
			std::unique_lock lk(queueMutex_);
			queueCv_.wait(lk, st, [&]() {
				return !prepareQueue_.empty() && uploadQueue_.size() < kMaxUploadQueueDepth;
			});
			if (st.stop_requested()) {
				break;
			}
			job = std::move(prepareQueue_.front());
			prepareQueue_.pop_front();
		}
		if (job.generation != generation_.load(std::memory_order_acquire)) {
			continue;
		}
		ProcessPrepareJob(std::move(job));
	}
}

void GpuTree3DManager::ProcessPrepareJob(PrepareJob&& job)
{
	if (!vfs_ || !diskCache_) {
		return;
	}

	const auto nifBytes = vfs_->ReadFile(job.modelPath);
	if (!nifBytes || nifBytes->empty()) {
		skippedSmall_.fetch_add(1u, std::memory_order_relaxed);
		return;
	}

	NifLoader loader;
	auto modelOpt = loader.LoadFromMemory(*nifBytes, job.modelPath, pbrCatalog_.get());
	if (!modelOpt || modelOpt->submeshes.empty() || !modelOpt->bounds.IsValid()) {
		skippedSmall_.fetch_add(1u, std::memory_order_relaxed);
		return;
	}

	const Vec3 size = modelOpt->bounds.max - modelOpt->bounds.min;
	const float maxSpan = std::max({ size.x, size.y, size.z });
	if (maxSpan < config_.minTreeSpan) {
		skippedSmall_.fetch_add(1u, std::memory_order_relaxed);
		return;
	}

	const std::uint32_t ratioPct = static_cast<std::uint32_t>(std::lround(config_.targetTriangleRatio * 100.0f));
	ContentHasher hasher;
	hasher.UpdateU32(kTree3DDdcFormatVersion);
	hasher.UpdateU32(ratioPct);
	hasher.Update(job.modelPath);
	hasher.Update(*nifBytes);
	bool isTruePbr = false;
	for (const NifSubmesh& sm : modelOpt->submeshes) {
		hasher.Update(sm.material.textureSlots[0]);
		hasher.Update(sm.material.pbr.rmaosPath);
		hasher.UpdateU32(sm.material.pbr.isTruePbr ? 1u : 0u);
		if (sm.material.pbr.isTruePbr) isTruePbr = true;
	}
	const ContentHash key = hasher.Finalize();

	TreeMeshAssetBlob blob{};
	bool fromCache = false;
	if (auto cachedBytes = diskCache_->Get("trees3d", key, "m3d")) {
		if (auto decoded = TreeMeshAssetBlob::Deserialize(*cachedBytes)) {
			if (!decoded->submeshes.empty()) {
				blob = std::move(*decoded);
				fromCache = true;
			}
		}
	}

	if (!fromCache) {
		blob.framingSphere = ComputeTightModelSphere(*modelOpt);
		blob.isTruePbr = isTruePbr;
		blob.submeshes.reserve(modelOpt->submeshes.size());

		for (const NifSubmesh& sm : modelOpt->submeshes) {
			if (sm.vertices.empty() || sm.indices.size() < 3u) {
				continue;
			}
			if (sm.material.isRefraction || sm.material.isEffectShader || sm.material.isBillboard) {
				continue;
			}

			// Foliage submeshes get a slightly higher triangle target (+10%) so crowns stay lush.
			MeshSimplifyOptions opts{};
			opts.targetIndexRatio = sm.material.alphaTestEnabled
				? std::clamp(config_.targetTriangleRatio + 0.10f, 0.20f, 1.0f)
				: config_.targetTriangleRatio;
			opts.maxGeometricError = 0.05f;
			opts.lockBorders = true;
			opts.preserveFoliageSilhouette = sm.material.alphaTestEnabled;

			SimplifiedSubmesh simp = MeshSimplifier::Simplify(sm.vertices, sm.indices, opts);
			if (simp.vertices.empty() || simp.indices.size() < 3u) {
				continue;
			}

			SimplifiedTreeSubmeshAsset asset{};
			asset.diffusePath = sm.material.textureSlots[0];
			asset.rmaosPath = sm.material.pbr.rmaosPath;
			asset.colorScale = sm.material.pbr.colorScale;
			asset.alphaTestThreshold = sm.material.alphaTestEnabled ? sm.material.alphaTestThreshold : 0.5f;
			asset.roughnessScale = sm.material.pbr.roughnessScale;
			asset.roughnessOffset = sm.material.pbr.roughnessOffset;

			std::uint32_t mFlags = TreeMeshMaterialFlags::None;
			if (sm.material.alphaTestEnabled) mFlags |= TreeMeshMaterialFlags::AlphaTest;
			if (sm.material.vertexColorsEnabled) mFlags |= TreeMeshMaterialFlags::VertexColors;
			if (sm.material.doubleSided) mFlags |= TreeMeshMaterialFlags::DoubleSided;
			if (sm.material.pbr.isTruePbr) mFlags |= TreeMeshMaterialFlags::TruePbr;
			if (sm.material.pbr.isFoliage) mFlags |= TreeMeshMaterialFlags::Foliage;
			asset.materialFlags = mFlags;

			asset.vertices = std::move(simp.vertices);
			asset.indices = std::move(simp.indices);

			// Merge submeshes sharing identical material state within the same tree NIF into one VB/IB
			// (~2x fewer 3D tree draw calls with bit-identical rendering).
			bool merged = false;
			for (SimplifiedTreeSubmeshAsset& existing : blob.submeshes) {
				if (CanMergeSubmeshMaterial(existing, asset) &&
					existing.vertices.size() + asset.vertices.size() <= kMaxMergedSubmeshVertices &&
					existing.indices.size() + asset.indices.size() <= kMaxMergedSubmeshIndices) {
					const std::uint32_t baseVertex = static_cast<std::uint32_t>(existing.vertices.size());
					existing.vertices.insert(existing.vertices.end(), asset.vertices.begin(), asset.vertices.end());
					existing.indices.reserve(existing.indices.size() + asset.indices.size());
					for (const std::uint32_t idx : asset.indices) {
						existing.indices.push_back(baseVertex + idx);
					}
					merged = true;
					break;
				}
			}
			if (!merged) {
				blob.submeshes.push_back(std::move(asset));
			}
		}

		if (blob.submeshes.empty()) {
			skippedSmall_.fetch_add(1u, std::memory_order_relaxed);
			return;
		}

		const auto serialized = blob.Serialize();
		if (!diskCache_->Put("trees3d", key, serialized, "m3d")) {
			if (!warnedDdcWriteFail_.exchange(true, std::memory_order_relaxed)) {
				logger::warn("[StreamLOD] Failed to persist 3D tree mesh DDC blob to '{}'", PathToUtf8(config_.ddcRoot));
			}
		}
		simplifiedOnCpu_.fetch_add(1u, std::memory_order_relaxed);
	}

	if (job.generation != generation_.load(std::memory_order_acquire)) {
		return;
	}

	// Pre-read DDS bytes off the render thread for textures not yet known to be uploaded on GPU.
	ReadyUploadJob upload{};
	upload.generation = job.generation;
	upload.bucketIndex = job.bucketIndex;
	upload.instanceOffset = job.instanceOffset;
	upload.instanceCapacity = job.instanceCapacity;
	upload.targetModelIndices = std::move(job.targetModelIndices);
	upload.fromCache = fromCache;
	upload.textures.resize(blob.submeshes.size());

	std::unordered_set<std::string> readInThisJob;
	const auto tryReadDds = [&](const std::string& path, std::vector<std::uint8_t>& outBytes) {
		if (path.empty()) return;
		if (!readInThisJob.insert(path).second) return;
		{
			std::scoped_lock lk(texSeenMutex_);
			if (knownTextures_.find(path) != knownTextures_.end() || !inflightTextures_.insert(path).second) {
				return;
			}
		}
		if (auto bytes = vfs_->ReadFile(path); bytes && !bytes->empty()) {
			outBytes = std::move(*bytes);
		} else {
			std::scoped_lock lk(texSeenMutex_);
			inflightTextures_.erase(path);
		}
	};

	for (std::size_t i = 0; i < blob.submeshes.size(); ++i) {
		const auto& sm = blob.submeshes[i];
		upload.textures[i].diffusePath = sm.diffusePath;
		upload.textures[i].rmaosPath = sm.rmaosPath;
		tryReadDds(sm.diffusePath, upload.textures[i].diffuseDds);
		tryReadDds(sm.rmaosPath, upload.textures[i].rmaosDds);
	}
	upload.blob = std::move(blob);

	{
		std::scoped_lock lk(queueMutex_);
		uploadQueue_.push_back(std::move(upload));
	}
}

winrt::com_ptr<ID3D11ShaderResourceView> GpuTree3DManager::AcquireOrUploadTexture(
	ID3D11Device* device,
	const std::string& normPath,
	std::span<const std::uint8_t> ddsBytes,
	std::uint32_t maxDim)
{
	if (normPath.empty()) {
		return nullptr;
	}
	if (auto it = textureCache_.find(normPath); it != textureCache_.end()) {
		return it->second;
	}

	std::vector<std::uint8_t> fallbackRead;
	std::span<const std::uint8_t> bytes = ddsBytes;
	if (bytes.empty() && vfs_) {
		if (auto loaded = vfs_->ReadFile(normPath)) {
			fallbackRead = std::move(*loaded);
			bytes = fallbackRead;
		}
	}

	auto srv = CreateClampedSrvFromDdsBytes(device, bytes, maxDim);
	textureCache_.emplace(normPath, srv);
	{
		std::scoped_lock lk(texSeenMutex_);
		knownTextures_.insert(normPath);
	}
	return srv;
}

bool GpuTree3DManager::UploadReadyModel(
	ID3D11Device* device,
	const ReadyUploadJob& job,
	float currentTimer)
{
	if (!device || job.bucketIndex >= bucketCapacity_ || job.blob.submeshes.empty()) {
		return false;
	}

	const float readyTime = std::max(0.001f, currentTimer);
	std::uint32_t uploadedSubs = 0u;
	std::uint32_t addedTris = 0u;

	for (std::size_t i = 0; i < job.blob.submeshes.size(); ++i) {
		const SimplifiedTreeSubmeshAsset& sm = job.blob.submeshes[i];
		if (sm.vertices.empty() || sm.indices.size() < 3u) {
			continue;
		}

		ResidentTree3DSubmesh rs{};
		rs.indexCount = static_cast<std::uint32_t>(sm.indices.size());
		rs.bucketIndex = job.bucketIndex;
		rs.instanceOffset = job.instanceOffset;
		rs.instanceCapacity = job.instanceCapacity;
		rs.readyTime = readyTime;
		rs.colorScale = sm.colorScale;
		rs.alphaTestThreshold = sm.alphaTestThreshold;
		rs.roughnessScale = sm.roughnessScale;
		rs.roughnessOffset = sm.roughnessOffset;
		rs.materialFlags = sm.materialFlags;

		D3D11_BUFFER_DESC vbd{};
		vbd.ByteWidth = static_cast<UINT>(sm.vertices.size() * sizeof(NifVertex));
		vbd.Usage = D3D11_USAGE_IMMUTABLE;
		vbd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		vbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		vbd.StructureByteStride = sizeof(NifVertex);
		D3D11_SUBRESOURCE_DATA vInit{ sm.vertices.data(), 0, 0 };
		try {
			rs.vertBuf = std::make_unique<Buffer>(vbd, &vInit, "StreamLOD::Tree3DVerts");
			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = static_cast<UINT>(sm.vertices.size());
			rs.vertBuf->CreateSRV(sd);
		} catch (...) {
			continue;
		}

		D3D11_BUFFER_DESC ibd{};
		ibd.ByteWidth = static_cast<UINT>(sm.indices.size() * sizeof(std::uint32_t));
		ibd.Usage = D3D11_USAGE_IMMUTABLE;
		ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		D3D11_SUBRESOURCE_DATA iInit{ sm.indices.data(), 0, 0 };
		if (FAILED(device->CreateBuffer(&ibd, &iInit, rs.idxBuf.put())) || !rs.idxBuf) {
			continue;
		}

		const bool isAlphaTest = (sm.materialFlags & TreeMeshMaterialFlags::AlphaTest) != 0u;
		const std::uint32_t diffMaxDim = isAlphaTest ? config_.maxFoliageTexDim : config_.maxBarkTexDim;

		if (i < job.textures.size()) {
			rs.diffuseSRV = AcquireOrUploadTexture(device, job.textures[i].diffusePath, job.textures[i].diffuseDds, diffMaxDim);
			rs.rmaosSRV = AcquireOrUploadTexture(device, job.textures[i].rmaosPath, job.textures[i].rmaosDds, config_.maxBarkTexDim);
		}
		if (!rs.diffuseSRV) {
			rs.diffuseSRV = fallbackWhiteSRV_;
		}

		SubmeshArgDesc desc{};
		desc.bucketIndex = rs.bucketIndex;
		desc.indexCount = rs.indexCount;
		desc.instanceCapacity = rs.instanceCapacity;

		PaddedTree3DDrawParamsSlot drawSlot{};
		drawSlot.cb.instanceOffset = rs.instanceOffset;
		drawSlot.cb.materialFlags = rs.materialFlags;
		drawSlot.cb.readyTime = rs.readyTime;
		drawSlot.cb.alphaTestThreshold = rs.alphaTestThreshold;
		drawSlot.cb.colorScale[0] = rs.colorScale[0];
		drawSlot.cb.colorScale[1] = rs.colorScale[1];
		drawSlot.cb.colorScale[2] = rs.colorScale[2];
		drawSlot.cb.colorScale[3] = 1.0f;
		drawSlot.cb.roughnessParams[0] = rs.roughnessScale;
		drawSlot.cb.roughnessParams[1] = rs.roughnessOffset;
		drawSlot.cb.roughnessParams[2] = rs.rmaosSRV ? 1.0f : 0.0f;
		drawSlot.cb.roughnessParams[3] = 0.0f;

		residentSubmeshes_.push_back(std::move(rs));
		submeshDescsCPU_.push_back(desc);
		submeshDrawParamsCPU_.push_back(drawSlot);
		addedTris += static_cast<std::uint32_t>(sm.indices.size() / 3u);
		++uploadedSubs;
	}

	if (uploadedSubs == 0u) {
		return false;
	}

	for (const std::uint32_t modelIdx : job.targetModelIndices) {
		if (modelIdx < bucketsCPU_.size()) {
			GpuTree3DModelBucket& b = bucketsCPU_[modelIdx];
			b.boundCenterX = job.blob.framingSphere.center.x;
			b.boundCenterY = job.blob.framingSphere.center.y;
			b.boundCenterZ = job.blob.framingSphere.center.z;
			b.boundRadius = std::max(job.blob.framingSphere.radius, 1.0f);
			b.bucketIndex = job.bucketIndex;
			b.instanceOffset = job.instanceOffset;
			b.instanceCapacity = job.instanceCapacity;
			b.readyTime = readyTime;
		}
	}

	if (job.bucketIndex < bucketBounds_.size()) {
		BucketWorldBounds& bb = bucketBounds_[job.bucketIndex];
		bb.localSphere = job.blob.framingSphere;
		bb.hasLocalSphere = true;
		RecomputeBucketWorldAabb(bb);
	}

	bucketsDirty_ = true;
	submeshDescsDirty_ = true;
	submeshDrawParamsDirty_ = true;
	sortedSubmeshOrderDirty_ = true;
	residentModels_.fetch_add(1u, std::memory_order_relaxed);
	totalTriangles_.fetch_add(addedTris, std::memory_order_relaxed);
	if (job.fromCache) {
		cacheHits_.fetch_add(1u, std::memory_order_relaxed);
	}
	return true;
}

bool GpuTree3DManager::Tick(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	float currentTimer,
	std::uint32_t maxUploadsThisFrame)
{
	if (!IsReady() || !device || !ctx) {
		return false;
	}

	bool anyUploaded = false;
	const std::uint64_t curGen = generation_.load(std::memory_order_acquire);

	bool poppedAny = false;
	for (std::uint32_t u = 0u; u < maxUploadsThisFrame; ++u) {
		ReadyUploadJob job{};
		{
			std::scoped_lock lk(queueMutex_);
			if (uploadQueue_.empty()) break;
			job = std::move(uploadQueue_.front());
			uploadQueue_.pop_front();
			poppedAny = true;
		}
		if (job.generation == curGen) {
			if (UploadReadyModel(device, job, currentTimer)) {
				anyUploaded = true;
			}
		}
		{
			std::scoped_lock lk(texSeenMutex_);
			for (const auto& t : job.textures) {
				if (!t.diffuseDds.empty()) inflightTextures_.erase(t.diffusePath);
				if (!t.rmaosDds.empty()) inflightTextures_.erase(t.rmaosPath);
			}
		}
	}
	if (poppedAny) {
		queueCv_.notify_one();
	}

	if (!submeshDescsCPU_.empty()) {
		const auto subCount = static_cast<std::uint32_t>(submeshDescsCPU_.size());
		(void)EnsureSubmeshArgsBuffers(device, subCount);
		(void)EnsureSubmeshDrawParamsBuffer(device, subCount);
	}
	if (bucketsDirty_) {
		UploadBucketsBuffer(ctx);
	}
	if (submeshDescsDirty_) {
		UploadSubmeshDescsBuffer(ctx);
	}
	if (submeshDrawParamsDirty_) {
		UploadSubmeshDrawParamsBuffer(ctx);
	}
	if (sortedSubmeshOrderDirty_) {
		RebuildSortedSubmeshOrder();
	}

	return anyUploaded;
}

bool GpuTree3DManager::FinalizeIndirectArgs(ID3D11DeviceContext* ctx)
{
	const std::uint32_t subCount = static_cast<std::uint32_t>(submeshDescsCPU_.size());
	if (!ctx || subCount == 0u || !submeshDescsBuf_ || !modelCountsBuf_ || !indirectArgsBuf_ || !finalizeParamsCB_) {
		return false;
	}

	ID3D11ComputeShader* cs = GetFinalizeCS();
	if (!cs) {
		return false;
	}

	FinalizeParamsCB cb{};
	cb.submeshCount = subCount;
	finalizeParamsCB_->Update(cb);

	ID3D11Buffer* cbs[1]{ finalizeParamsCB_->CB() };
	ID3D11ShaderResourceView* srvs[2]{ submeshDescsBuf_->srv.get(), modelCountsBuf_->srv.get() };
	ID3D11UnorderedAccessView* uavs[1]{ indirectArgsBuf_->uav.get() };

	ctx->CSSetShader(cs, nullptr, 0);
	ctx->CSSetConstantBuffers(0, 1, cbs);
	ctx->CSSetShaderResources(0, 2, srvs);
	ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

	const std::uint32_t groups = (subCount + kFinalizeGroupSize - 1u) / kFinalizeGroupSize;
	ctx->Dispatch(groups, 1u, 1u);

	ID3D11UnorderedAccessView* nullUAVs[1]{ nullptr };
	ID3D11ShaderResourceView* nullSRVs[2]{ nullptr, nullptr };
	ctx->CSSetUnorderedAccessViews(0, 1, nullUAVs, nullptr);
	ctx->CSSetShaderResources(0, 2, nullSRVs);
	ctx->CSSetShader(nullptr, nullptr, 0);
	return true;
}

bool GpuTree3DManager::Render(ID3D11DeviceContext* ctx, const Tree3DRenderInput& input)
{
	if (!ctx || !IsReady() || residentSubmeshes_.empty() || !indirectArgsBuf_ ||
		!input.vs || !input.ps || !input.renderParamsCB || !input.cellFadeCB || !input.instancesSRV ||
		!globals::state || !globals::state->sharedDataCB) {
		return false;
	}
	if (!input.isDepthPrepass && (!globals::state->permutationCB || !globals::state->featureDataCB)) {
		return false;
	}

	ID3D11Buffer* perFrameBuf = input.perFrameCB
		? input.perFrameCB
		: (globals::game::perFrame.get() ? *globals::game::perFrame.get() : nullptr);
	if (!perFrameBuf) {
		return false;
	}

	if (sortedSubmeshOrderDirty_) {
		RebuildSortedSubmeshOrder();
	}
	if (sortedSubmeshOrder_.empty()) {
		lastSubmittedDraws_.store(0u, std::memory_order_relaxed);
		return true;
	}

	if (submeshDrawParamsDirty_) {
		UploadSubmeshDrawParamsBuffer(ctx);
	}

	winrt::com_ptr<ID3D11DeviceContext1> ctx1;
	if (cbOffsettingSupported_ &&
		submeshDrawParamsBuf_ &&
		!submeshDrawParamsDirty_ &&
		submeshDrawParamsCapacity_ >= residentSubmeshes_.size()) {
		(void)ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), ctx1.put_void());
	}
	const bool useOffsetting = (ctx1 != nullptr);
	if (!useOffsetting && !fallbackDrawParamsCB_) {
		return false;
	}

	// Evaluate per-bucket conservative world AABB visibility ONCE on CPU (skips out-of-frustum
	// and regional/out-of-range tree species before touching D3D11 draw submission).
	bucketVisibleScratch_.assign(bucketCapacity_, 1u);
	const bool doDistCull = (input.max3DDistance > 0.0f);
	const float maxDistSq = doDistCull ? (input.max3DDistance * input.max3DDistance) : 0.0f;
	if (input.enableFrustumCull || doDistCull) {
		const std::size_t boundCount = std::min<std::size_t>(bucketCapacity_, bucketBounds_.size());
		for (std::size_t b = 0u; b < boundCount; ++b) {
			const BucketWorldBounds& bb = bucketBounds_[b];
			if (!bb.valid) {
				continue;
			}
			if (doDistCull && DistanceSqPointToAabb(input.cameraPos, bb.worldAabb) > maxDistSq) {
				bucketVisibleScratch_[b] = 0u;
				continue;
			}
			if (input.enableFrustumCull && !input.frustum.IntersectsAabb(bb.worldAabb)) {
				bucketVisibleScratch_[b] = 0u;
				continue;
			}
		}
	}

	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	ID3D11Buffer* renderCB[1]{ input.renderParamsCB };
	ID3D11Buffer* cellFadeCB[1]{ input.cellFadeCB };
	ID3D11Buffer* sharedCB[1]{ globals::state->sharedDataCB->CB() };
	ID3D11Buffer* perFrameCB[1]{ perFrameBuf };
	ID3D11ShaderResourceView* sharedVsSRVs[4]{
		input.instancesSRV,
		visibleIndicesBuf_->srv.get(),
		bucketsBuf_->srv.get(),
		input.impostorMetaSRV
	};

	ctx->VSSetShader(input.vs, nullptr, 0);
	ctx->VSSetConstantBuffers(0, 1, renderCB);
	ctx->VSSetConstantBuffers(2, 1, cellFadeCB);
	ctx->VSSetConstantBuffers(5, 1, sharedCB);
	ctx->VSSetConstantBuffers(12, 1, perFrameCB);
	ctx->VSSetShaderResources(1, 4, sharedVsSRVs);

	if (!input.isDepthPrepass) {
		ctx->PSSetShader(input.ps, nullptr, 0);
	}
	ctx->PSSetConstantBuffers(0, 1, renderCB);
	ctx->PSSetConstantBuffers(12, 1, perFrameCB);
	if (!input.isDepthPrepass) {
		ID3D11Buffer* hostPSCBs[3]{
			globals::state->permutationCB->CB(),
			globals::state->sharedDataCB->CB(),
			globals::state->featureDataCB->CB()
		};
		ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
	}
	ID3D11SamplerState* samplers[2]{ input.anisoWrapSampler, input.linearSampler };
	ctx->PSSetSamplers(0, input.isDepthPrepass ? 1u : 2u, samplers);

	if (!useOffsetting) {
		ID3D11Buffer* fallbackCB[1]{ fallbackDrawParamsCB_->CB() };
		ctx->VSSetConstantBuffers(1, 1, fallbackCB);
		ctx->PSSetConstantBuffers(1, 1, fallbackCB);
	}

	ID3D11Buffer* indirectArgs = indirectArgsBuf_->resource.get();
	ID3D11Buffer* drawParamsBuf = submeshDrawParamsBuf_.get();
	ID3D11ShaderResourceView* fallbackWhite = fallbackWhiteSRV_.get();
	int lastDoubleSided = -1;
	int lastDepthNullPs = -1;
	ID3D11ShaderResourceView* lastBoundDiffuse = nullptr;
	ID3D11ShaderResourceView* lastBoundRmaos = nullptr;
	bool psSrvsInitialized = false;
	const float fadeDur = std::max(0.05f, input.fadeInSeconds);
	std::uint32_t submittedDraws = 0u;

	for (const std::uint32_t s : sortedSubmeshOrder_) {
		if (s >= residentSubmeshes_.size() || s >= submeshDrawParamsCPU_.size()) {
			continue;
		}
		const ResidentTree3DSubmesh& sub = residentSubmeshes_[s];
		if (!sub.vertBuf || !sub.idxBuf || sub.indexCount == 0u) {
			continue;
		}
		if (sub.bucketIndex < bucketVisibleScratch_.size() && bucketVisibleScratch_[sub.bucketIndex] == 0u) {
			continue;
		}

		const int ds = ((sub.materialFlags & TreeMeshMaterialFlags::DoubleSided) != 0u) ? 1 : 0;
		if (ds != lastDoubleSided) {
			ID3D11RasterizerState* rs = ds ? input.rsDoubleSided : input.rsSolid;
			if (rs) {
				ctx->RSSetState(rs);
			}
			lastDoubleSided = ds;
		}

		int wantNullPs = 0;
		if (input.isDepthPrepass) {
			// Hardware double-speed Z-only rasterization is safe ONLY when the trunk cannot dither-discard
			// in the color pass (no alpha-test, no stream fade-in, no active-cell fade, and no 3D<->Impostor cross-fade).
			// Otherwise run DEPTH_ONLY PS so depth and deferred color produce bit-identical IGN dither masks!
			const bool alphaTest = (sub.materialFlags & TreeMeshMaterialFlags::AlphaTest) != 0u;
			const bool settled = !input.anyActiveCellFading && !input.crossFadeActive &&
				((input.currentTimer <= 0.0f) || ((input.currentTimer - sub.readyTime) >= fadeDur));
			wantNullPs = (!alphaTest && settled) ? 1 : 0;
			if (wantNullPs != lastDepthNullPs) {
				ctx->PSSetShader(wantNullPs ? nullptr : input.ps, nullptr, 0);
				lastDepthNullPs = wantNullPs;
			}
		}

		if (useOffsetting) {
			const UINT firstConst = static_cast<UINT>(s * 16u);
			const UINT numConsts = 16u;
			ctx1->VSSetConstantBuffers1(1u, 1u, &drawParamsBuf, &firstConst, &numConsts);
			if (!wantNullPs) {
				ctx1->PSSetConstantBuffers1(1u, 1u, &drawParamsBuf, &firstConst, &numConsts);
			}
		} else {
			fallbackDrawParamsCB_->Update(submeshDrawParamsCPU_[s].cb);
		}

		ID3D11ShaderResourceView* vertSRV[1]{ sub.vertBuf->srv.get() };
		ctx->VSSetShaderResources(0, 1, vertSRV);
		ctx->IASetIndexBuffer(sub.idxBuf.get(), DXGI_FORMAT_R32_UINT, 0u);

		if (input.isDepthPrepass) {
			if (!wantNullPs) {
				ID3D11ShaderResourceView* diff = sub.diffuseSRV ? sub.diffuseSRV.get() : fallbackWhite;
				if (!psSrvsInitialized || diff != lastBoundDiffuse) {
					ctx->PSSetShaderResources(0, 1, &diff);
					lastBoundDiffuse = diff;
					psSrvsInitialized = true;
				}
			}
		} else {
			ID3D11ShaderResourceView* diff = sub.diffuseSRV ? sub.diffuseSRV.get() : fallbackWhite;
			ID3D11ShaderResourceView* rmaos = sub.rmaosSRV ? sub.rmaosSRV.get() : fallbackWhite;
			if (!psSrvsInitialized || diff != lastBoundDiffuse || rmaos != lastBoundRmaos) {
				ID3D11ShaderResourceView* subPsSRVs[2]{ diff, rmaos };
				ctx->PSSetShaderResources(0, 2, subPsSRVs);
				lastBoundDiffuse = diff;
				lastBoundRmaos = rmaos;
				psSrvsInitialized = true;
			}
		}

		ctx->DrawIndexedInstancedIndirect(indirectArgs, static_cast<UINT>(s * 20u));
		++submittedDraws;
	}

	ID3D11ShaderResourceView* nullVs5[5]{ nullptr, nullptr, nullptr, nullptr, nullptr };
	ID3D11ShaderResourceView* nullPs2[2]{ nullptr, nullptr };
	ctx->VSSetShaderResources(0, 5, nullVs5);
	ctx->PSSetShaderResources(0, 2, nullPs2);
	if (useOffsetting) {
		ID3D11Buffer* nullCB[1]{ nullptr };
		ctx->VSSetConstantBuffers(1, 1, nullCB);
		ctx->PSSetConstantBuffers(1, 1, nullCB);
	}

	lastSubmittedDraws_.store(submittedDraws, std::memory_order_relaxed);
	return true;
}

Tree3DStats GpuTree3DManager::GetStats() const
{
	Tree3DStats s{};
	s.totalModelsQueued = totalModelsQueued_.load(std::memory_order_relaxed);
	s.residentModels = residentModels_.load(std::memory_order_relaxed);
	s.residentSubmeshes = static_cast<std::uint32_t>(residentSubmeshes_.size());
	s.totalTriangles = totalTriangles_.load(std::memory_order_relaxed);
	s.cacheHits = cacheHits_.load(std::memory_order_relaxed);
	s.simplifiedOnCpu = simplifiedOnCpu_.load(std::memory_order_relaxed);
	s.skippedSmallOrEmpty = skippedSmall_.load(std::memory_order_relaxed);
	s.uniqueTexturesResident = static_cast<std::uint32_t>(textureCache_.size());
	{
		std::scoped_lock lk(queueMutex_);
		s.pendingPrepare = static_cast<std::uint32_t>(prepareQueue_.size());
		s.pendingUpload = static_cast<std::uint32_t>(uploadQueue_.size());
	}
	s.lastSubmittedDraws = lastSubmittedDraws_.load(std::memory_order_relaxed);
	return s;
}

} // namespace streamlod::adapter
