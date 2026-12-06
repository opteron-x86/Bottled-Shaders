#include "GpuImpostorBaker.h"

#include <DirectXTex.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "streamlod/FoliageAlpha.h"
#include "streamlod/OctahedralMath.h"
#include "streamlod/PathUtf8.h"

namespace streamlod::adapter
{
namespace
{
constexpr std::uint32_t kDdcFormatVersion = 2u;
constexpr std::uint32_t kBakeFlagAlphaTest = 1u << 0;
constexpr std::uint32_t kBakeFlagVertexColors = 1u << 1;
constexpr std::uint32_t kBakeFlagHasRmaos = 1u << 2;
constexpr std::uint32_t kBakeFlagDoubleSided = 1u << 3;
constexpr std::uint32_t kMetaFlagReady = 1u << 0;
constexpr std::uint32_t kMetaFlagTruePbr = 1u << 1;

[[nodiscard]] std::uint8_t ClampU8(float v) noexcept
{
	return static_cast<std::uint8_t>(std::clamp(std::lround(v), 0L, 255L));
}

[[nodiscard]] BoundingSphere ComputeTightFramingSphere(const NifModel& model) noexcept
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

// Downsamples a 2x supersampled bake (e.g. 1024x1024 -> 512x512) into mip 0 on the worker
// thread using alpha-weighted RGB/normal/depth averaging and foliage-preserving coverage alpha
// so thin pine needles & twigs survive anti-aliasing cleanly without breaking into sparse dots.
void Resolve2xSupersampledBake(
	const Rgba8Image& srcAlbedo,
	const Rgba8Image& srcNormalRough,
	const R8Image& srcDepth,
	std::uint32_t targetRes,
	Rgba8Image& dstAlbedo,
	Rgba8Image& dstNormalRough,
	R8Image& dstDepth)
{
	if (srcAlbedo.width == targetRes && srcAlbedo.height == targetRes) {
		dstAlbedo = srcAlbedo;
		dstNormalRough = srcNormalRough;
		dstDepth = srcDepth;
		return;
	}

	const std::uint32_t scale = std::max(1u, srcAlbedo.width / std::max(1u, targetRes));
	dstAlbedo.width = targetRes;
	dstAlbedo.height = targetRes;
	dstAlbedo.pixels.assign(static_cast<std::size_t>(targetRes) * targetRes * 4u, 0u);

	dstNormalRough.width = targetRes;
	dstNormalRough.height = targetRes;
	dstNormalRough.pixels.resize(static_cast<std::size_t>(targetRes) * targetRes * 4u);

	dstDepth.width = targetRes;
	dstDepth.height = targetRes;
	dstDepth.pixels.assign(static_cast<std::size_t>(targetRes) * targetRes, 128u);

	const float totalSamples = static_cast<float>(scale * scale);

	for (std::uint32_t y = 0u; y < targetRes; ++y) {
		for (std::uint32_t x = 0u; x < targetRes; ++x) {
			float sumR = 0.0f;
			float sumG = 0.0f;
			float sumB = 0.0f;
			float sumNx = 0.0f;
			float sumNy = 0.0f;
			float sumNz = 0.0f;
			float sumRough = 0.0f;
			float sumDepth = 0.0f;
			std::uint32_t hits = 0u;

			for (std::uint32_t sy = 0u; sy < scale; ++sy) {
				const std::uint32_t py = std::min(y * scale + sy, srcAlbedo.height - 1u);
				for (std::uint32_t sx = 0u; sx < scale; ++sx) {
					const std::uint32_t px = std::min(x * scale + sx, srcAlbedo.width - 1u);
					const std::size_t pIdx = static_cast<std::size_t>(py) * srcAlbedo.width + px;
					const std::size_t rgbaIdx = pIdx * 4u;

					if (srcAlbedo.pixels[rgbaIdx + 3u] == 0u) {
						continue;
					}
					++hits;
					sumR += static_cast<float>(srcAlbedo.pixels[rgbaIdx + 0u]);
					sumG += static_cast<float>(srcAlbedo.pixels[rgbaIdx + 1u]);
					sumB += static_cast<float>(srcAlbedo.pixels[rgbaIdx + 2u]);

					sumNx += (static_cast<float>(srcNormalRough.pixels[rgbaIdx + 0u]) / 255.0f) * 2.0f - 1.0f;
					sumNy += (static_cast<float>(srcNormalRough.pixels[rgbaIdx + 1u]) / 255.0f) * 2.0f - 1.0f;
					sumNz += (static_cast<float>(srcNormalRough.pixels[rgbaIdx + 2u]) / 255.0f) * 2.0f - 1.0f;
					sumRough += static_cast<float>(srcNormalRough.pixels[rgbaIdx + 3u]);
					sumDepth += static_cast<float>(srcDepth.pixels[pIdx]);
				}
			}

			const std::size_t outP = static_cast<std::size_t>(y) * targetRes + x;
			const std::size_t outRgba = outP * 4u;
			if (hits == 0u) {
				dstNormalRough.pixels[outRgba + 0u] = 128u;
				dstNormalRough.pixels[outRgba + 1u] = 128u;
				dstNormalRough.pixels[outRgba + 2u] = 255u;
				dstNormalRough.pixels[outRgba + 3u] = 217u;
				dstDepth.pixels[outP] = 128u;
				continue;
			}

			const float invHits = 1.0f / static_cast<float>(hits);
			const float coverage = static_cast<float>(hits) / totalSamples;
			// Sub-linear coverage lift (pow 0.625): 1/4 -> 0.42, 2/4 -> 0.65, 3/4 -> 0.84, 4/4 -> 1.00.
			// Preserves anti-aliased foliage silhouettes while keeping 1-of-4 thin needles above cutoff.
			const float liftedAlpha = std::pow(std::clamp(coverage, 0.0f, 1.0f), 0.625f);

			dstAlbedo.pixels[outRgba + 0u] = ClampU8(sumR * invHits);
			dstAlbedo.pixels[outRgba + 1u] = ClampU8(sumG * invHits);
			dstAlbedo.pixels[outRgba + 2u] = ClampU8(sumB * invHits);
			dstAlbedo.pixels[outRgba + 3u] = ClampU8(liftedAlpha * 255.0f);

			const Vec3 n = Normalize({ sumNx, sumNy, sumNz }, { 0.0f, 0.0f, 1.0f });
			dstNormalRough.pixels[outRgba + 0u] = ClampU8((n.x * 0.5f + 0.5f) * 255.0f);
			dstNormalRough.pixels[outRgba + 1u] = ClampU8((n.y * 0.5f + 0.5f) * 255.0f);
			dstNormalRough.pixels[outRgba + 2u] = ClampU8((n.z * 0.5f + 0.5f) * 255.0f);
			dstNormalRough.pixels[outRgba + 3u] = ClampU8(sumRough * invHits);
			dstDepth.pixels[outP] = ClampU8(sumDepth * invHits);
		}
	}
}

[[nodiscard]] std::uint32_t ComputeBcSafeMipCount(std::uint32_t resolution) noexcept
{
	// Stop at 4x4 so every BC3/BC4 mip level is block-aligned.
	std::uint32_t mips = 1u;
	std::uint32_t dim = resolution;
	while (dim > 4u) {
		dim >>= 1u;
		++mips;
	}
	return mips;
}

[[nodiscard]] std::uint32_t SanitizeResolution(std::uint32_t res) noexcept
{
	if (res >= 1024u) return 1024u;
	if (res >= 512u) return 512u;
	return 256u;
}

[[nodiscard]] bool CompressRgbaChainToBc3(
	const std::vector<Rgba8Image>& mips,
	std::vector<ImpostorMipSlice>& outSlices)
{
	outSlices.clear();
	outSlices.reserve(mips.size());

	for (const Rgba8Image& mip : mips) {
		DirectX::Image srcImg{};
		srcImg.width = mip.width;
		srcImg.height = mip.height;
		srcImg.format = DXGI_FORMAT_R8G8B8A8_UNORM;
		srcImg.rowPitch = static_cast<std::size_t>(mip.width) * 4u;
		srcImg.slicePitch = srcImg.rowPitch * mip.height;
		srcImg.pixels = const_cast<std::uint8_t*>(mip.pixels.data());

		DirectX::ScratchImage compressed;
		const HRESULT hr = DirectX::Compress(
			srcImg,
			DXGI_FORMAT_BC3_UNORM,
			DirectX::TEX_COMPRESS_DEFAULT | DirectX::TEX_COMPRESS_PARALLEL,
			DirectX::TEX_THRESHOLD_DEFAULT,
			compressed);
		if (FAILED(hr) || compressed.GetImageCount() == 0u) {
			return false;
		}
		const DirectX::Image* dst = compressed.GetImage(0, 0, 0);
		if (!dst || !dst->pixels) {
			return false;
		}

		ImpostorMipSlice slice{};
		slice.width = static_cast<std::uint32_t>(dst->width);
		slice.height = static_cast<std::uint32_t>(dst->height);
		slice.rowPitch = static_cast<std::uint32_t>(dst->rowPitch);
		slice.slicePitch = static_cast<std::uint32_t>(dst->slicePitch);
		slice.bytes.assign(dst->pixels, dst->pixels + dst->slicePitch);
		outSlices.push_back(std::move(slice));
	}
	return true;
}

[[nodiscard]] bool CompressR8ChainToBc4(
	const std::vector<R8Image>& mips,
	std::vector<ImpostorMipSlice>& outSlices)
{
	outSlices.clear();
	outSlices.reserve(mips.size());

	for (const R8Image& mip : mips) {
		DirectX::Image srcImg{};
		srcImg.width = mip.width;
		srcImg.height = mip.height;
		srcImg.format = DXGI_FORMAT_R8_UNORM;
		srcImg.rowPitch = mip.width;
		srcImg.slicePitch = static_cast<std::size_t>(mip.width) * mip.height;
		srcImg.pixels = const_cast<std::uint8_t*>(mip.pixels.data());

		DirectX::ScratchImage compressed;
		const HRESULT hr = DirectX::Compress(
			srcImg,
			DXGI_FORMAT_BC4_UNORM,
			DirectX::TEX_COMPRESS_DEFAULT | DirectX::TEX_COMPRESS_PARALLEL,
			DirectX::TEX_THRESHOLD_DEFAULT,
			compressed);
		if (FAILED(hr) || compressed.GetImageCount() == 0u) {
			return false;
		}
		const DirectX::Image* dst = compressed.GetImage(0, 0, 0);
		if (!dst || !dst->pixels) {
			return false;
		}

		ImpostorMipSlice slice{};
		slice.width = static_cast<std::uint32_t>(dst->width);
		slice.height = static_cast<std::uint32_t>(dst->height);
		slice.rowPitch = static_cast<std::uint32_t>(dst->rowPitch);
		slice.slicePitch = static_cast<std::uint32_t>(dst->slicePitch);
		slice.bytes.assign(dst->pixels, dst->pixels + dst->slicePitch);
		outSlices.push_back(std::move(slice));
	}
	return true;
}

[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateSrvFromDdsBytes(
	ID3D11Device* device,
	std::span<const std::uint8_t> ddsBytes)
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

	// Always strip _SRGB (CREATETEX_IGNORE_SRGB) when creating bake SRVs so TruePBR BC7_UNORM_SRGB
	// textures and vanilla BC7_UNORM/BC3_UNORM textures both bake consistent sRGB values into the
	// R8G8B8A8_UNORM sheet, and TreeImpostor.hlsl linearizes sRGB -> working space exactly once.
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	if (FAILED(DirectX::CreateShaderResourceViewEx(
			device,
			img.GetImages(),
			img.GetImageCount(),
			meta,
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

GpuImpostorBaker::~GpuImpostorBaker()
{
	StopWorker();
}

void GpuImpostorBaker::SetupResources(const ImpostorBakeConfig& config)
{
	config_ = config;
	config_.sheetResolution = SanitizeResolution(config_.sheetResolution);
	config_.gridDim = std::clamp(config_.gridDim, 4u, 16u);
	// 0 = Unlimited (up to D3D11's max 2048 Texture2DArray slices, dynamically sized to active unique models).
	config_.maxSlices = (config_.maxSlices == 0u) ? 2048u : std::clamp(config_.maxSlices, 32u, 2048u);
	mipLevels_ = ComputeBcSafeMipCount(config_.sheetResolution);

	diskCache_ = std::make_unique<DiskCache>(config_.ddcRoot, kDdcFormatVersion);

	auto* device = globals::d3d::device;
	if (!device) {
		return;
	}

	bakeParamsCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<BakeParamsCB>(),
		"StreamLOD::BakeParamsCB");

	const bool statesOk = CreateStaticBakeStates(device);
	const bool rtsOk = AllocateOffscreenBakeTargets(device);
	initialized_ = statesOk && rtsOk;
}

void GpuImpostorBaker::ClearShaderCache()
{
	if (bakeVS_) {
		bakeVS_->Release();
		bakeVS_ = nullptr;
	}
	if (bakePS_) {
		bakePS_->Release();
		bakePS_ = nullptr;
	}
}

void GpuImpostorBaker::StopWorker()
{
	if (worker_.joinable()) {
		worker_.request_stop();
		queueCv_.notify_all();
		worker_.join();
	}
}

void GpuImpostorBaker::PauseForCacheClear()
{
	StopWorker();
	++generation_;
	std::scoped_lock lk(queueMutex_);
	prepareQueue_.clear();
	gpuBakeQueue_.clear();
	compressQueue_.clear();
	uploadQueue_.clear();
}

void GpuImpostorBaker::Release()
{
	StopWorker();
	ClearShaderCache();

	{
		std::scoped_lock lk(queueMutex_);
		prepareQueue_.clear();
		gpuBakeQueue_.clear();
		compressQueue_.clear();
		uploadQueue_.clear();
	}

	albedoArraySRV_ = nullptr;
	albedoArrayTex_ = nullptr;
	normalRoughArraySRV_ = nullptr;
	normalRoughArrayTex_ = nullptr;
	depthArraySRV_ = nullptr;
	depthArrayTex_ = nullptr;

	bakeAlbedoRTV_ = nullptr;
	bakeAlbedoRT_ = nullptr;
	bakeNormalRTV_ = nullptr;
	bakeNormalRT_ = nullptr;
	bakeDepthRTV_ = nullptr;
	bakeDepthRT_ = nullptr;
	bakeDSV_ = nullptr;
	bakeDSVTex_ = nullptr;

	stagingAlbedo_ = nullptr;
	stagingNormal_ = nullptr;
	stagingDepth_ = nullptr;

	bakeDSState_ = nullptr;
	bakeRSCullBack_ = nullptr;
	bakeRSCullNone_ = nullptr;
	bakeBlendOpaque_ = nullptr;
	bakeLinearWrapSampler_ = nullptr;
	fallbackWhiteSRV_ = nullptr;

	bakeParamsCB_.reset();
	modelMetaBuf_.reset();
	modelMetaCPU_.clear();
	arrayCapacity_ = 0u;
	initialized_ = false;
}

bool GpuImpostorBaker::CreateStaticBakeStates(ID3D11Device* device)
{
	{
		D3D11_DEPTH_STENCIL_DESC ds{};
		ds.DepthEnable = TRUE;
		ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, bakeDSState_.put()))) return false;
	}
	{
		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		rs.CullMode = D3D11_CULL_BACK;
		rs.FrontCounterClockwise = TRUE;
		rs.DepthClipEnable = TRUE;
		if (FAILED(device->CreateRasterizerState(&rs, bakeRSCullBack_.put()))) return false;

		rs.CullMode = D3D11_CULL_NONE;
		if (FAILED(device->CreateRasterizerState(&rs, bakeRSCullNone_.put()))) return false;
	}
	{
		D3D11_BLEND_DESC bs{};
		bs.RenderTarget[0].BlendEnable = FALSE;
		bs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(device->CreateBlendState(&bs, bakeBlendOpaque_.put()))) return false;
	}
	{
		D3D11_SAMPLER_DESC sd{};
		// 8x anisotropic filtering + -1.5 mip bias prevents grazing-angle pine needle & twig
		// branch cards from collapsing into low-alpha coarse mips during offscreen baking.
		sd.Filter = D3D11_FILTER_ANISOTROPIC;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.MipLODBias = -1.5f;
		sd.MaxAnisotropy = 8u;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		sd.MinLOD = 0.0f;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&sd, bakeLinearWrapSampler_.put()))) return false;
	}
	{
		// 1x1 white fallback texture so missing diffuse/RMAOS textures never sample black/null.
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
		if (FAILED(device->CreateTexture2D(&td, &init, tex.put()))) return false;
		if (FAILED(device->CreateShaderResourceView(tex.get(), nullptr, fallbackWhiteSRV_.put()))) return false;
	}
	return true;
}

bool GpuImpostorBaker::AllocateOffscreenBakeTargets(ID3D11Device* device)
{
	// Render offscreen bakes at 2x supersampled resolution (capped at 2048x2048) and resolve
	// 2x2 subpixels asynchronously on the worker thread into sheetResolution^2 mip 0.
	bakeResolution_ = std::min(2048u, config_.sheetResolution * 2u);
	const std::uint32_t res = bakeResolution_;

	bakeAlbedoRTV_ = nullptr;
	bakeAlbedoRT_ = nullptr;
	bakeNormalRTV_ = nullptr;
	bakeNormalRT_ = nullptr;
	bakeDepthRTV_ = nullptr;
	bakeDepthRT_ = nullptr;
	bakeDSV_ = nullptr;
	bakeDSVTex_ = nullptr;
	stagingAlbedo_ = nullptr;
	stagingNormal_ = nullptr;
	stagingDepth_ = nullptr;

	const auto makeRtAndStaging = [&](DXGI_FORMAT fmt,
									  winrt::com_ptr<ID3D11Texture2D>& rtTex,
									  winrt::com_ptr<ID3D11RenderTargetView>& rtv,
									  winrt::com_ptr<ID3D11Texture2D>& stagingTex,
									  const char* name) -> bool {
		D3D11_TEXTURE2D_DESC td{};
		td.Width = res;
		td.Height = res;
		td.MipLevels = 1u;
		td.ArraySize = 1u;
		td.Format = fmt;
		td.SampleDesc.Count = 1u;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_RENDER_TARGET;
		if (FAILED(device->CreateTexture2D(&td, nullptr, rtTex.put()))) return false;
		if (FAILED(device->CreateRenderTargetView(rtTex.get(), nullptr, rtv.put()))) return false;
		Util::SetResourceName(rtTex.get(), name);

		td.Usage = D3D11_USAGE_STAGING;
		td.BindFlags = 0u;
		td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		if (FAILED(device->CreateTexture2D(&td, nullptr, stagingTex.put()))) return false;
		return true;
	};

	if (!makeRtAndStaging(DXGI_FORMAT_R8G8B8A8_UNORM, bakeAlbedoRT_, bakeAlbedoRTV_, stagingAlbedo_, "StreamLOD::BakeAlbedoRT"))
		return false;
	if (!makeRtAndStaging(DXGI_FORMAT_R8G8B8A8_UNORM, bakeNormalRT_, bakeNormalRTV_, stagingNormal_, "StreamLOD::BakeNormalRT"))
		return false;
	if (!makeRtAndStaging(DXGI_FORMAT_R8_UNORM, bakeDepthRT_, bakeDepthRTV_, stagingDepth_, "StreamLOD::BakeDepthRT"))
		return false;

	D3D11_TEXTURE2D_DESC dsvTd{};
	dsvTd.Width = res;
	dsvTd.Height = res;
	dsvTd.MipLevels = 1u;
	dsvTd.ArraySize = 1u;
	dsvTd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
	dsvTd.SampleDesc.Count = 1u;
	dsvTd.Usage = D3D11_USAGE_DEFAULT;
	dsvTd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
	if (FAILED(device->CreateTexture2D(&dsvTd, nullptr, bakeDSVTex_.put()))) return false;
	if (FAILED(device->CreateDepthStencilView(bakeDSVTex_.get(), nullptr, bakeDSV_.put()))) return false;
	Util::SetResourceName(bakeDSVTex_.get(), "StreamLOD::BakeDSV");

	return true;
}

bool GpuImpostorBaker::AllocateTextureArrays(ID3D11Device* device, std::uint32_t sliceCount)
{
	const std::uint32_t res = config_.sheetResolution;
	const std::uint32_t cappedSlices = std::clamp(sliceCount, 1u, config_.maxSlices);
	const std::uint32_t alignedSlices = std::min(config_.maxSlices, ((cappedSlices + 31u) / 32u) * 32u);

	albedoArraySRV_ = nullptr;
	albedoArrayTex_ = nullptr;
	normalRoughArraySRV_ = nullptr;
	normalRoughArrayTex_ = nullptr;
	depthArraySRV_ = nullptr;
	depthArrayTex_ = nullptr;
	arrayCapacity_ = 0u;

	const auto makeArray = [&](DXGI_FORMAT fmt,
							   winrt::com_ptr<ID3D11Texture2D>& tex,
							   winrt::com_ptr<ID3D11ShaderResourceView>& srv,
							   const char* name) -> bool {
		D3D11_TEXTURE2D_DESC td{};
		td.Width = res;
		td.Height = res;
		td.MipLevels = mipLevels_;
		td.ArraySize = alignedSlices;
		td.Format = fmt;
		td.SampleDesc.Count = 1u;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(device->CreateTexture2D(&td, nullptr, tex.put()))) return false;
		Util::SetResourceName(tex.get(), name);

		D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
		sd.Format = fmt;
		sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		sd.Texture2DArray.MostDetailedMip = 0u;
		sd.Texture2DArray.MipLevels = mipLevels_;
		sd.Texture2DArray.FirstArraySlice = 0u;
		sd.Texture2DArray.ArraySize = alignedSlices;
		if (FAILED(device->CreateShaderResourceView(tex.get(), &sd, srv.put()))) return false;
		Util::SetResourceName(srv.get(), "%s SRV", name);
		return true;
	};

	if (!makeArray(DXGI_FORMAT_BC3_UNORM, albedoArrayTex_, albedoArraySRV_, "StreamLOD::ImpostorAlbedoArray"))
		return false;
	if (!makeArray(DXGI_FORMAT_BC3_UNORM, normalRoughArrayTex_, normalRoughArraySRV_, "StreamLOD::ImpostorNormalRoughArray"))
		return false;
	if (!makeArray(DXGI_FORMAT_BC4_UNORM, depthArrayTex_, depthArraySRV_, "StreamLOD::ImpostorDepthArray"))
		return false;

	arrayCapacity_ = alignedSlices;
	logger::info(
		"[StreamLOD] Allocated impostor Texture2DArray: {} slices x {}x{} ({} mips, {}x{} octahedral grid, BC3+BC3+BC4)",
		arrayCapacity_, res, res, mipLevels_, config_.gridDim, config_.gridDim);
	return true;
}

bool GpuImpostorBaker::EnsureModelMetaBuffer(ID3D11Device* device, std::uint32_t modelCount)
{
	if (!device || modelCount == 0u) return false;
	modelMetaCPU_.assign(modelCount, GpuImpostorModelMeta{});
	modelMetaBuf_.reset();

	D3D11_BUFFER_DESC bd{};
	bd.ByteWidth = modelCount * static_cast<UINT>(sizeof(GpuImpostorModelMeta));
	bd.Usage = D3D11_USAGE_DYNAMIC;
	bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	bd.StructureByteStride = sizeof(GpuImpostorModelMeta);

	try {
		modelMetaBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::ImpostorModelMeta");
		D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
		sd.Format = DXGI_FORMAT_UNKNOWN;
		sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		sd.Buffer.FirstElement = 0u;
		sd.Buffer.NumElements = modelCount;
		modelMetaBuf_->CreateSRV(sd);
	} catch (...) {
		logger::error("[StreamLOD] Failed to create ImpostorModelMeta StructuredBuffer ({} models)", modelCount);
		modelMetaBuf_.reset();
		return false;
	}
	metaDirty_ = true;
	return true;
}

void GpuImpostorBaker::UploadModelMetaBuffer(ID3D11DeviceContext* ctx)
{
	if (!metaDirty_ || !ctx || !modelMetaBuf_ || modelMetaCPU_.empty()) return;

	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (SUCCEEDED(ctx->Map(modelMetaBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
		std::memcpy(mapped.pData, modelMetaCPU_.data(), modelMetaCPU_.size() * sizeof(GpuImpostorModelMeta));
		ctx->Unmap(modelMetaBuf_->resource.get(), 0u);
		metaDirty_ = false;
	}
}

bool GpuImpostorBaker::BeginWorldspaceModels(
	ID3D11Device* device,
	std::shared_ptr<const VirtualFileSystem> vfs,
	std::shared_ptr<const TruePbrCatalog> pbrCatalog,
	const std::vector<IndexedBaseModel>& allModels,
	const std::vector<std::uint32_t>& activeModelIndices,
	const ImpostorBakeConfig& config)
{
	if (!device || !vfs || allModels.empty() || activeModelIndices.empty()) {
		return false;
	}

	StopWorker();

	const bool resChanged =
		SanitizeResolution(config.sheetResolution) != config_.sheetResolution ||
		config.gridDim != config_.gridDim ||
		config.maxSlices != config_.maxSlices;

	config_ = config;
	config_.sheetResolution = SanitizeResolution(config_.sheetResolution);
	config_.gridDim = std::clamp(config_.gridDim, 4u, 16u);
	// 0 = Unlimited (up to D3D11's max 2048 Texture2DArray slices, dynamically sized to active unique models).
	config_.maxSlices = (config_.maxSlices == 0u) ? 2048u : std::clamp(config_.maxSlices, 32u, 2048u);
	mipLevels_ = ComputeBcSafeMipCount(config_.sheetResolution);
	diskCache_ = std::make_unique<DiskCache>(config_.ddcRoot, kDdcFormatVersion);

	if (resChanged || !initialized_) {
		if (!AllocateOffscreenBakeTargets(device)) return false;
		if (!bakeDSState_ && !CreateStaticBakeStates(device)) return false;
		initialized_ = true;
	}

	// Deduplicate slices by canonical NIF path so shared NIFs occupy only 1 Texture2DArray slice.
	std::unordered_map<std::string, std::size_t> pathToJobIdx;
	std::vector<PrepareJob> jobs;
	for (const std::uint32_t mIdx : activeModelIndices) {
		if (mIdx >= allModels.size()) continue;
		const IndexedBaseModel& m = allModels[mIdx];
		if (m.modelPath.empty()) continue;

		auto [it, inserted] = pathToJobIdx.emplace(m.modelPath, jobs.size());
		if (inserted) {
			if (jobs.size() >= config_.maxSlices) {
				pathToJobIdx.erase(it);
				continue;
			}
			PrepareJob pj{};
			pj.sliceIndex = static_cast<std::uint32_t>(jobs.size());
			pj.modelPath = m.modelPath;
			pj.targetModelIndices.push_back(mIdx);
			jobs.push_back(std::move(pj));
		} else {
			jobs[it->second].targetModelIndices.push_back(mIdx);
		}
	}

	if (jobs.empty()) {
		return false;
	}

	if (!AllocateTextureArrays(device, static_cast<std::uint32_t>(jobs.size()))) {
		return false;
	}
	if (!EnsureModelMetaBuffer(device, static_cast<std::uint32_t>(allModels.size()))) {
		return false;
	}

	vfs_ = std::move(vfs);
	pbrCatalog_ = std::move(pbrCatalog);

	{
		std::scoped_lock lk(queueMutex_);
		++generation_;
		prepareQueue_.clear();
		gpuBakeQueue_.clear();
		compressQueue_.clear();
		uploadQueue_.clear();
		for (auto& j : jobs) {
			prepareQueue_.push_back(std::move(j));
		}
	}

	totalModelsQueued_.store(static_cast<std::uint32_t>(jobs.size()), std::memory_order_relaxed);
	residentSlices_.store(0u, std::memory_order_relaxed);
	cacheHits_.store(0u, std::memory_order_relaxed);
	bakedOnGpu_.store(0u, std::memory_order_relaxed);
	skippedSmall_.store(0u, std::memory_order_relaxed);

	worker_ = std::jthread([this](std::stop_token st) { WorkerLoop(st); });
	return true;
}

void GpuImpostorBaker::WorkerLoop(std::stop_token st)
{
	constexpr std::size_t kMaxGpuBakeQueueDepth = 6u;
	constexpr std::size_t kMaxUploadQueueDepth = 16u;

	while (!st.stop_requested()) {
		CompressJob compressJob{};
		bool hasCompress = false;
		PrepareJob prepareJob{};
		bool hasPrepare = false;

		{
			std::unique_lock lk(queueMutex_);
			queueCv_.wait(lk, st, [&]() {
				const bool canCompress = !compressQueue_.empty() && uploadQueue_.size() < kMaxUploadQueueDepth;
				const bool canPrepare = !prepareQueue_.empty() &&
					gpuBakeQueue_.size() < kMaxGpuBakeQueueDepth &&
					uploadQueue_.size() < kMaxUploadQueueDepth;
				return canCompress || canPrepare;
			});
			if (st.stop_requested()) {
				break;
			}
			// Prioritize finishing post-bake compression & DDC saves before queuing more bakes.
			if (!compressQueue_.empty() && uploadQueue_.size() < kMaxUploadQueueDepth) {
				compressJob = std::move(compressQueue_.front());
				compressQueue_.pop_front();
				hasCompress = true;
			} else if (!prepareQueue_.empty() &&
				gpuBakeQueue_.size() < kMaxGpuBakeQueueDepth &&
				uploadQueue_.size() < kMaxUploadQueueDepth) {
				prepareJob = std::move(prepareQueue_.front());
				prepareQueue_.pop_front();
				hasPrepare = true;
			}
		}

		if (hasCompress) {
			ProcessCompressJob(std::move(compressJob));
		} else if (hasPrepare) {
			ProcessPrepareJob(std::move(prepareJob));
		}
	}
}

void GpuImpostorBaker::ProcessPrepareJob(PrepareJob&& job)
{
	if (!vfs_ || !diskCache_) return;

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

	// Build content-addressed DDC key covering format, resolution, grid, NIF bytes, and PBR material config.
	ContentHasher hasher;
	hasher.UpdateU32(kDdcFormatVersion);
	hasher.UpdateU32(config_.sheetResolution);
	hasher.UpdateU32(config_.gridDim);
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

	// Fast path: persistent DDC cache hit! Skip GPU bake & BC3/BC4 compression completely.
	if (auto cachedBytes = diskCache_->Get("trees", key, "imp")) {
		if (auto blob = ImpostorAssetBlob::Deserialize(*cachedBytes)) {
			if (blob->sheetResolution == config_.sheetResolution &&
				blob->gridDim == config_.gridDim &&
				blob->dxgiAlbedoFormat == static_cast<std::uint32_t>(DXGI_FORMAT_BC3_UNORM) &&
				blob->dxgiDepthFormat == static_cast<std::uint32_t>(DXGI_FORMAT_BC4_UNORM) &&
				blob->albedoMips.size() == mipLevels_) {
				ReadyUploadJob upload{};
				upload.sliceIndex = job.sliceIndex;
				upload.targetModelIndices = std::move(job.targetModelIndices);
				upload.blob = std::move(*blob);
				upload.fromCache = true;
				{
					std::scoped_lock lk(queueMutex_);
					uploadQueue_.push_back(std::move(upload));
				}
				return;
			}
		}
	}

	// Cache miss: preload submesh DDS textures off the render thread for the budgeted GPU bake.
	GpuBakeJob bake{};
	bake.sliceIndex = job.sliceIndex;
	bake.cacheKey = key;
	bake.targetModelIndices = std::move(job.targetModelIndices);
	bake.framingSphere = ComputeTightFramingSphere(*modelOpt);
	bake.isTruePbr = isTruePbr;
	bake.submeshTextures.resize(modelOpt->submeshes.size());
	for (std::size_t i = 0; i < modelOpt->submeshes.size(); ++i) {
		const NifMaterial& mat = modelOpt->submeshes[i].material;
		if (!mat.textureSlots[0].empty()) {
			if (auto d = vfs_->ReadFile(mat.textureSlots[0])) {
				bake.submeshTextures[i].diffuseDds = std::move(*d);
			}
		}
		if (!mat.pbr.rmaosPath.empty()) {
			if (auto r = vfs_->ReadFile(mat.pbr.rmaosPath)) {
				bake.submeshTextures[i].rmaosDds = std::move(*r);
			}
		}
	}
	bake.model = std::move(*modelOpt);

	{
		std::scoped_lock lk(queueMutex_);
		gpuBakeQueue_.push_back(std::move(bake));
	}
}

void GpuImpostorBaker::ProcessCompressJob(CompressJob&& job)
{
	// 0. Resolve 2x supersampled readback into sheetResolution x sheetResolution mip 0.
	Rgba8Image resolvedAlbedo;
	Rgba8Image resolvedNormal;
	R8Image resolvedDepth;
	Resolve2xSupersampledBake(
		job.albedoMip0,
		job.normalRoughMip0,
		job.depthMip0,
		config_.sheetResolution,
		resolvedAlbedo,
		resolvedNormal,
		resolvedDepth);

	// 1. Run transparent-RGB edge dilation + alpha-coverage-preserving mip generation on Albedo+Alpha!
	FoliageMipOptions foliageOpts{};
	foliageOpts.alphaCutoff = 0.35f;
	foliageOpts.bc7Headroom = 0.03f;
	foliageOpts.dilationPasses = 8u;
	foliageOpts.maxMipLevels = mipLevels_;

	const auto albedoMips = GenerateCoveragePreservingMipChain(resolvedAlbedo, foliageOpts);
	const auto normalMips = GenerateNormalRoughnessMipChain(resolvedNormal, mipLevels_);
	const auto depthMips = GenerateDepthMipChain(resolvedDepth, mipLevels_);

	ImpostorAssetBlob blob{};
	blob.sheetResolution = config_.sheetResolution;
	blob.gridDim = config_.gridDim;
	blob.dxgiAlbedoFormat = static_cast<std::uint32_t>(DXGI_FORMAT_BC3_UNORM);
	blob.dxgiNormalRoughFormat = static_cast<std::uint32_t>(DXGI_FORMAT_BC3_UNORM);
	blob.dxgiDepthFormat = static_cast<std::uint32_t>(DXGI_FORMAT_BC4_UNORM);
	blob.framingSphere = job.framingSphere;
	blob.isTruePbr = job.isTruePbr;

	if (!CompressRgbaChainToBc3(albedoMips, blob.albedoMips) ||
		!CompressRgbaChainToBc3(normalMips, blob.normalRoughMips) ||
		!CompressR8ChainToBc4(depthMips, blob.depthMips)) {
		if (!warnedCompressFail_.exchange(true, std::memory_order_relaxed)) {
			logger::warn("[StreamLOD] DirectXTex BC3/BC4 compression failed for impostor slice {}", job.sliceIndex);
		}
		return;
	}

	// Persist atomically into StreamLOD/DDC/trees/<hh>/<hash>.imp
	if (diskCache_) {
		const auto serialized = blob.Serialize();
		if (!diskCache_->Put("trees", job.cacheKey, serialized, "imp")) {
			if (!warnedDdcWriteFail_.exchange(true, std::memory_order_relaxed)) {
				logger::warn("[StreamLOD] Failed to persist impostor DDC blob to '{}'", PathToUtf8(config_.ddcRoot));
			}
		}
	}

	ReadyUploadJob upload{};
	upload.sliceIndex = job.sliceIndex;
	upload.targetModelIndices = std::move(job.targetModelIndices);
	upload.blob = std::move(blob);
	upload.fromCache = false;

	{
		std::scoped_lock lk(queueMutex_);
		uploadQueue_.push_back(std::move(upload));
	}
}

ID3D11VertexShader* GpuImpostorBaker::GetBakeVS()
{
	if (!bakeVS_) {
		bakeVS_ = static_cast<ID3D11VertexShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\BakeImpostor.hlsl", {}, "vs_5_0"));
	}
	return bakeVS_;
}

ID3D11PixelShader* GpuImpostorBaker::GetBakePS()
{
	if (!bakePS_) {
		bakePS_ = static_cast<ID3D11PixelShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\BakeImpostor.hlsl", {}, "ps_5_0"));
	}
	return bakePS_;
}

bool GpuImpostorBaker::ExecuteSingleGpuBake(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	const GpuBakeJob& job,
	CompressJob& outReadback)
{
	ID3D11VertexShader* vs = GetBakeVS();
	ID3D11PixelShader* ps = GetBakePS();
	if (!vs || !ps || !bakeParamsCB_ || !bakeAlbedoRTV_ || !bakeNormalRTV_ || !bakeDepthRTV_ || !bakeDSV_) {
		return false;
	}

	// Upload submesh vertex/index buffers + decode DDS textures once for all gridDim^2 views.
	struct PreparedSubmeshGpu
	{
		std::unique_ptr<Buffer> vertBuf;
		winrt::com_ptr<ID3D11Buffer> idxBuf;
		std::uint32_t indexCount = 0u;
		winrt::com_ptr<ID3D11ShaderResourceView> diffuseSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> rmaosSRV;
		NifMaterial material;
	};
	std::vector<PreparedSubmeshGpu> gpuSubs;
	gpuSubs.reserve(job.model.submeshes.size());

	for (std::size_t i = 0; i < job.model.submeshes.size(); ++i) {
		const NifSubmesh& sm = job.model.submeshes[i];
		if (sm.vertices.empty() || sm.indices.empty()) continue;
		if (sm.material.isRefraction || sm.material.isEffectShader || sm.material.isBillboard) continue;

		PreparedSubmeshGpu gs{};
		gs.material = sm.material;
		gs.indexCount = static_cast<std::uint32_t>(sm.indices.size());

		D3D11_BUFFER_DESC vbd{};
		vbd.ByteWidth = static_cast<UINT>(sm.vertices.size() * sizeof(NifVertex));
		vbd.Usage = D3D11_USAGE_IMMUTABLE;
		vbd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		vbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		vbd.StructureByteStride = sizeof(NifVertex);
		D3D11_SUBRESOURCE_DATA vInit{ sm.vertices.data(), 0, 0 };
		try {
			gs.vertBuf = std::make_unique<Buffer>(vbd, &vInit, "StreamLOD::BakeTempVerts");
			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = static_cast<UINT>(sm.vertices.size());
			gs.vertBuf->CreateSRV(sd);
		} catch (...) {
			continue;
		}

		D3D11_BUFFER_DESC ibd{};
		ibd.ByteWidth = static_cast<UINT>(sm.indices.size() * sizeof(std::uint32_t));
		ibd.Usage = D3D11_USAGE_IMMUTABLE;
		ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		D3D11_SUBRESOURCE_DATA iInit{ sm.indices.data(), 0, 0 };
		if (FAILED(device->CreateBuffer(&ibd, &iInit, gs.idxBuf.put()))) continue;

		if (i < job.submeshTextures.size()) {
			gs.diffuseSRV = CreateSrvFromDdsBytes(device, job.submeshTextures[i].diffuseDds);
			gs.rmaosSRV = CreateSrvFromDdsBytes(device, job.submeshTextures[i].rmaosDds);
		}
		if (!gs.diffuseSRV) gs.diffuseSRV = fallbackWhiteSRV_;
		gpuSubs.push_back(std::move(gs));
	}

	if (gpuSubs.empty()) {
		return false;
	}

	host::ScopedD3D11StateGuard guard(ctx);

	ID3D11RenderTargetView* rtvs[3]{ bakeAlbedoRTV_.get(), bakeNormalRTV_.get(), bakeDepthRTV_.get() };
	const float clearAlbedo[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	const float clearNormal[4]{ 0.5f, 0.5f, 1.0f, 0.85f };
	// Clear background depth to 0.5 (neutral mid-plane, depthFromPlane == 0) so bilinear filtering
	// along foliage silhouette edges never induces spurious parallax jumps.
	const float clearDepth[4]{ 0.5f, 0.5f, 0.5f, 0.5f };
	ctx->ClearRenderTargetView(rtvs[0], clearAlbedo);
	ctx->ClearRenderTargetView(rtvs[1], clearNormal);
	ctx->ClearRenderTargetView(rtvs[2], clearDepth);
	ctx->ClearDepthStencilView(bakeDSV_.get(), D3D11_CLEAR_DEPTH, 1.0f, 0u);

	ctx->OMSetRenderTargets(3, rtvs, bakeDSV_.get());
	const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	ctx->OMSetBlendState(bakeBlendOpaque_.get(), blendFactor, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(bakeDSState_.get(), 0u);
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	ID3D11Buffer* cb = bakeParamsCB_->CB();
	ID3D11SamplerState* smp = bakeLinearWrapSampler_.get();
	ctx->VSSetShader(vs, nullptr, 0);
	ctx->VSSetConstantBuffers(0, 1, &cb);
	ctx->PSSetShader(ps, nullptr, 0);
	ctx->PSSetConstantBuffers(0, 1, &cb);
	ctx->PSSetSamplers(0, 1, &smp);

	const std::uint32_t gridDim = config_.gridDim;
	const float cellPx = static_cast<float>(bakeResolution_) / static_cast<float>(gridDim);

	for (std::uint32_t cy = 0u; cy < gridDim; ++cy) {
		for (std::uint32_t cx = 0u; cx < gridDim; ++cx) {
			D3D11_VIEWPORT vp{};
			vp.TopLeftX = static_cast<float>(cx) * cellPx;
			vp.TopLeftY = static_cast<float>(cy) * cellPx;
			vp.Width = cellPx;
			vp.Height = cellPx;
			vp.MinDepth = 0.0f;
			vp.MaxDepth = 1.0f;
			ctx->RSSetViewports(1, &vp);

			const Vec3 viewDir = HemiOctahedralGridDirection(cx, cy, gridDim);
			const OctahedralViewBasis basis = BuildImpostorBasis(viewDir);

			for (const PreparedSubmeshGpu& gs : gpuSubs) {
				BakeParamsCB bcb{};
				bcb.sphereCenterAndRadius[0] = job.framingSphere.center.x;
				bcb.sphereCenterAndRadius[1] = job.framingSphere.center.y;
				bcb.sphereCenterAndRadius[2] = job.framingSphere.center.z;
				bcb.sphereCenterAndRadius[3] = std::max(job.framingSphere.radius, 1.0f);

				bcb.viewRight[0] = basis.right.x;
				bcb.viewRight[1] = basis.right.y;
				bcb.viewRight[2] = basis.right.z;
				bcb.viewUp[0] = basis.up.x;
				bcb.viewUp[1] = basis.up.y;
				bcb.viewUp[2] = basis.up.z;
				bcb.viewForward[0] = basis.forward.x;
				bcb.viewForward[1] = basis.forward.y;
				bcb.viewForward[2] = basis.forward.z;

				bcb.colorScaleAndCutoff[0] = gs.material.pbr.colorScale[0];
				bcb.colorScaleAndCutoff[1] = gs.material.pbr.colorScale[1];
				bcb.colorScaleAndCutoff[2] = gs.material.pbr.colorScale[2];
				bcb.colorScaleAndCutoff[3] = gs.material.alphaTestEnabled ? gs.material.alphaTestThreshold : 0.5f;

				std::uint32_t bFlags = 0u;
				if (gs.material.alphaTestEnabled) bFlags |= kBakeFlagAlphaTest;
				if (gs.material.vertexColorsEnabled) bFlags |= kBakeFlagVertexColors;
				if (gs.rmaosSRV) bFlags |= kBakeFlagHasRmaos;
				if (gs.material.doubleSided) bFlags |= kBakeFlagDoubleSided;

				bcb.roughnessAndFlags[0] = gs.material.pbr.roughnessScale;
				bcb.roughnessAndFlags[1] = gs.material.pbr.roughnessOffset;
				std::memcpy(&bcb.roughnessAndFlags[2], &bFlags, sizeof(bFlags));
				bakeParamsCB_->Update(bcb);

				ctx->RSSetState(gs.material.doubleSided ? bakeRSCullNone_.get() : bakeRSCullBack_.get());
				ctx->IASetIndexBuffer(gs.idxBuf.get(), DXGI_FORMAT_R32_UINT, 0u);

				ID3D11ShaderResourceView* vSrv = gs.vertBuf->srv.get();
				ctx->VSSetShaderResources(0, 1, &vSrv);

				ID3D11ShaderResourceView* pSrvs[2]{
					gs.diffuseSRV.get(),
					gs.rmaosSRV ? gs.rmaosSRV.get() : fallbackWhiteSRV_.get()
				};
				ctx->PSSetShaderResources(0, 2, pSrvs);

				ctx->DrawIndexed(gs.indexCount, 0u, 0);
			}
		}
	}

	ID3D11ShaderResourceView* nullSrvs[2]{ nullptr, nullptr };
	ctx->VSSetShaderResources(0, 1, nullSrvs);
	ctx->PSSetShaderResources(0, 2, nullSrvs);
	ctx->OMSetRenderTargets(0, nullptr, nullptr);

	// Copy offscreen RTs into staging buffers and read back into CPU memory for async mip + BC3/BC4 compression.
	ctx->CopyResource(stagingAlbedo_.get(), bakeAlbedoRT_.get());
	ctx->CopyResource(stagingNormal_.get(), bakeNormalRT_.get());
	ctx->CopyResource(stagingDepth_.get(), bakeDepthRT_.get());

	const std::uint32_t res = bakeResolution_;
	outReadback.sliceIndex = job.sliceIndex;
	outReadback.cacheKey = job.cacheKey;
	outReadback.targetModelIndices = job.targetModelIndices;
	outReadback.framingSphere = job.framingSphere;
	outReadback.isTruePbr = job.isTruePbr;

	const auto readbackRgba = [&](ID3D11Texture2D* stg, Rgba8Image& dst) -> bool {
		D3D11_MAPPED_SUBRESOURCE m{};
		if (FAILED(ctx->Map(stg, 0u, D3D11_MAP_READ, 0u, &m))) return false;
		dst.width = res;
		dst.height = res;
		dst.pixels.resize(static_cast<std::size_t>(res) * res * 4u);
		const auto* srcRows = static_cast<const std::uint8_t*>(m.pData);
		for (std::uint32_t y = 0; y < res; ++y) {
			std::memcpy(dst.pixels.data() + static_cast<std::size_t>(y) * res * 4u,
				srcRows + static_cast<std::size_t>(y) * m.RowPitch,
				static_cast<std::size_t>(res) * 4u);
		}
		ctx->Unmap(stg, 0u);
		return true;
	};

	const auto readbackR8 = [&](ID3D11Texture2D* stg, R8Image& dst) -> bool {
		D3D11_MAPPED_SUBRESOURCE m{};
		if (FAILED(ctx->Map(stg, 0u, D3D11_MAP_READ, 0u, &m))) return false;
		dst.width = res;
		dst.height = res;
		dst.pixels.resize(static_cast<std::size_t>(res) * res);
		const auto* srcRows = static_cast<const std::uint8_t*>(m.pData);
		for (std::uint32_t y = 0; y < res; ++y) {
			std::memcpy(dst.pixels.data() + static_cast<std::size_t>(y) * res,
				srcRows + static_cast<std::size_t>(y) * m.RowPitch,
				res);
		}
		ctx->Unmap(stg, 0u);
		return true;
	};

	return readbackRgba(stagingAlbedo_.get(), outReadback.albedoMip0) &&
	       readbackRgba(stagingNormal_.get(), outReadback.normalRoughMip0) &&
	       readbackR8(stagingDepth_.get(), outReadback.depthMip0);
}

bool GpuImpostorBaker::UploadCompressedSlice(
	ID3D11DeviceContext* ctx,
	const ReadyUploadJob& job,
	float currentTimer)
{
	if (!ctx || job.sliceIndex >= arrayCapacity_ ||
		!albedoArrayTex_ || !normalRoughArrayTex_ || !depthArrayTex_) {
		return false;
	}

	const auto uploadChain = [&](ID3D11Texture2D* tex, const std::vector<ImpostorMipSlice>& mips) {
		const std::uint32_t count = std::min<std::uint32_t>(static_cast<std::uint32_t>(mips.size()), mipLevels_);
		for (std::uint32_t mip = 0u; mip < count; ++mip) {
			const UINT subres = D3D11CalcSubresource(mip, job.sliceIndex, mipLevels_);
			ctx->UpdateSubresource(
				tex,
				subres,
				nullptr,
				mips[mip].bytes.data(),
				mips[mip].rowPitch,
				mips[mip].slicePitch);
		}
	};

	uploadChain(albedoArrayTex_.get(), job.blob.albedoMips);
	uploadChain(normalRoughArrayTex_.get(), job.blob.normalRoughMips);
	uploadChain(depthArrayTex_.get(), job.blob.depthMips);

	for (const std::uint32_t modelIdx : job.targetModelIndices) {
		if (modelIdx < modelMetaCPU_.size()) {
			GpuImpostorModelMeta& meta = modelMetaCPU_[modelIdx];
			meta.boundCenterX = job.blob.framingSphere.center.x;
			meta.boundCenterY = job.blob.framingSphere.center.y;
			meta.boundCenterZ = job.blob.framingSphere.center.z;
			meta.boundRadius = std::max(job.blob.framingSphere.radius, 1.0f);
			meta.sliceIndex = job.sliceIndex;
			meta.gridDim = job.blob.gridDim;
			meta.readyTime = std::max(0.001f, currentTimer);
			meta.flags = kMetaFlagReady | (job.blob.isTruePbr ? kMetaFlagTruePbr : 0u);
		}
	}
	metaDirty_ = true;
	residentSlices_.fetch_add(1u, std::memory_order_relaxed);
	if (job.fromCache) {
		cacheHits_.fetch_add(1u, std::memory_order_relaxed);
	}
	return true;
}

bool GpuImpostorBaker::Tick(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	float currentTimer,
	std::uint32_t maxBakesThisFrame,
	std::uint32_t maxUploadsThisFrame)
{
	if (!initialized_ || !device || !ctx) {
		return false;
	}

	bool anyUploaded = false;
	bool wokeWorker = false;

	// 1. Drain ready DDC cache hits & compressed slices into the Texture2DArray (very cheap).
	for (std::uint32_t u = 0u; u < maxUploadsThisFrame; ++u) {
		ReadyUploadJob job{};
		{
			std::scoped_lock lk(queueMutex_);
			if (uploadQueue_.empty()) break;
			job = std::move(uploadQueue_.front());
			uploadQueue_.pop_front();
			wokeWorker = true;
		}
		if (UploadCompressedSlice(ctx, job, currentTimer)) {
			anyUploaded = true;
		}
	}

	// 2. Execute strictly budgeted GPU offscreen bakes (default 1 tree/frame, ~0.5 ms).
	for (std::uint32_t b = 0u; b < maxBakesThisFrame; ++b) {
		GpuBakeJob bakeJob{};
		{
			std::scoped_lock lk(queueMutex_);
			if (gpuBakeQueue_.empty()) break;
			bakeJob = std::move(gpuBakeQueue_.front());
			gpuBakeQueue_.pop_front();
			wokeWorker = true;
		}

		CompressJob readback{};
		if (ExecuteSingleGpuBake(device, ctx, bakeJob, readback)) {
			bakedOnGpu_.fetch_add(1u, std::memory_order_relaxed);
			{
				std::scoped_lock lk(queueMutex_);
				compressQueue_.push_back(std::move(readback));
			}
			wokeWorker = true;
		}
	}
	if (wokeWorker) {
		queueCv_.notify_one();
	}

	if (metaDirty_) {
		UploadModelMetaBuffer(ctx);
	}

	return anyUploaded;
}

ImpostorBakerStats GpuImpostorBaker::GetStats() const
{
	ImpostorBakerStats s{};
	s.totalModelsQueued = totalModelsQueued_.load(std::memory_order_relaxed);
	s.residentSlices = residentSlices_.load(std::memory_order_relaxed);
	s.cacheHits = cacheHits_.load(std::memory_order_relaxed);
	s.bakedOnGpu = bakedOnGpu_.load(std::memory_order_relaxed);
	s.skippedSmallOrEmpty = skippedSmall_.load(std::memory_order_relaxed);
	s.arraySliceCapacity = arrayCapacity_;
	s.sheetResolution = config_.sheetResolution;
	s.gridDim = config_.gridDim;

	{
		std::scoped_lock lk(queueMutex_);
		s.pendingPrepare = static_cast<std::uint32_t>(prepareQueue_.size());
		s.pendingGpuBake = static_cast<std::uint32_t>(gpuBakeQueue_.size());
		s.pendingCompress = static_cast<std::uint32_t>(compressQueue_.size());
		s.pendingUpload = static_cast<std::uint32_t>(uploadQueue_.size());
	}
	return s;
}

} // namespace streamlod::adapter
