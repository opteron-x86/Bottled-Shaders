#include "GpuDistantGrassManager.h"

#include <DirectXTex.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>

namespace streamlod::adapter
{
namespace
{
constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
constexpr float kBuildingPadWorldUnits = 32.0f;
constexpr float kBuildingMaskTexelWorldUnits = 256.0f;
constexpr std::uint32_t kProceduralGridDim = 512u; // 64x64 groups of 8x8 threads = 262,144 candidates (world-snapped, frustum-culled)
constexpr std::uint32_t kProceduralGroupDim = 64u;
constexpr std::uint32_t kCachedCellGroupThreads = 64u;
constexpr std::uint32_t kCachedCellRequestBudgetPerFrame = 8u;

// Flags matching `GenerateDistantGrass.cs.hlsl` & `DistantGrass.hlsl`.
constexpr std::uint32_t kSpeciesFlagFitToSlope = 1u << 0;
constexpr std::uint32_t kSpeciesFlagUniformScaling = 1u << 1;
constexpr std::uint32_t kSpeciesFlagUnderwater = 1u << 2;
constexpr std::uint32_t kSpeciesFlagResident = 1u << 3;

constexpr std::uint32_t kLutFlagRoadOrExclusion = 1u << 0;
constexpr std::uint32_t kLutFlagHasValidSpecies = 1u << 1;

constexpr std::uint32_t kBladeFlagFitToSlope = 1u << 0;
constexpr std::uint32_t kBladeFlagFromCache = 1u << 1;

constexpr std::uint32_t kGenFlagFrustumCull = 1u << 0;
constexpr std::uint32_t kGenFlagActiveCellCull = 1u << 1;
constexpr std::uint32_t kGenFlagHasBuildingMask = 1u << 2;
constexpr std::uint32_t kGenFlagHasCachedCells = 1u << 3;
constexpr std::uint32_t kGenFlagHasCellFadeCB = 1u << 4;

constexpr std::uint32_t kGrassDrawFlagHasMacroAlbedo = 1u << 0;
constexpr std::uint32_t kGrassDrawFlagHasVertexColor = 1u << 1;
constexpr std::uint32_t kGrassDrawFlagReverseZ = 1u << 2;

struct DrawInstancedIndirectArgs
{
	std::uint32_t vertexCountPerInstance = 12u; // 2 crossed quads = 4 tris = 12 verts
	std::uint32_t instanceCount = 0u;
	std::uint32_t startVertexLocation = 0u;
	std::uint32_t startInstanceLocation = 0u;
};
static_assert(sizeof(DrawInstancedIndirectArgs) == 16);

[[nodiscard]] std::uint8_t FloatToU8(float v) noexcept
{
	const float clamped = std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
	return static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(clamped * 255.0f)), 0, 255));
}

[[nodiscard]] std::uint32_t PackRgba8(float r, float g, float b, float a) noexcept
{
	return static_cast<std::uint32_t>(FloatToU8(r)) |
	       (static_cast<std::uint32_t>(FloatToU8(g)) << 8u) |
	       (static_cast<std::uint32_t>(FloatToU8(b)) << 16u) |
	       (static_cast<std::uint32_t>(FloatToU8(a)) << 24u);
}

[[nodiscard]] std::uint32_t PackBladeNormalBrightnessFade(
	float nx,
	float ny,
	float brightness,
	float fade) noexcept
{
	const std::uint32_t bx = FloatToU8(nx * 0.5f + 0.5f);
	const std::uint32_t by = FloatToU8(ny * 0.5f + 0.5f);
	const std::uint32_t br = FloatToU8(brightness * 0.5f); // [0..2] -> [0..255]
	const std::uint32_t bf = FloatToU8(fade);
	return bx | (by << 8u) | (br << 16u) | (bf << 24u);
}

[[nodiscard]] std::uint32_t HashU32(std::uint32_t v) noexcept
{
	v ^= v >> 16u;
	v *= 0x7FEB352Du;
	v ^= v >> 15u;
	v *= 0x846CA68Bu;
	v ^= v >> 16u;
	return v;
}

[[nodiscard]] std::string NormalizePathKey(std::string_view p)
{
	std::string out;
	out.reserve(p.size());
	for (char c : p) {
		if (c == '/') c = '\\';
		if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
		out.push_back(c);
	}
	return out;
}

// Strips _SRGB so BC7_UNORM_SRGB / BC3_UNORM_SRGB / R8G8B8A8_UNORM_SRGB textures decode into
// consistent sRGB bytes (matching GpuTerrainManager / GpuImpostorBaker before single-pass linearization).
[[nodiscard]] DXGI_FORMAT StripSrgbFormat(DXGI_FORMAT fmt) noexcept
{
	switch (fmt) {
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
	case DXGI_FORMAT_BC1_UNORM_SRGB: return DXGI_FORMAT_BC1_UNORM;
	case DXGI_FORMAT_BC2_UNORM_SRGB: return DXGI_FORMAT_BC2_UNORM;
	case DXGI_FORMAT_BC3_UNORM_SRGB: return DXGI_FORMAT_BC3_UNORM;
	case DXGI_FORMAT_BC7_UNORM_SRGB: return DXGI_FORMAT_BC7_UNORM;
	default: return fmt;
	}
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
	if (SUCCEEDED(device->CreateTexture2D(&td, &init, tex.put())) && tex) {
		Util::SetResourceName(tex.get(), "StreamLOD::DistantGrassFallbackWhite");
		(void)device->CreateShaderResourceView(tex.get(), nullptr, srv.put());
	}
	return srv;
}

// Generates a natural multi-blade procedural green grass tuft texture (256x256 RGBA8)
// with coverage-preserving FoliageAlpha mips for Slice 0 (zero-stall Frame-1 fallback!).
[[nodiscard]] std::vector<Rgba8Image> BuildProceduralFallbackGrassMipChain(
	std::uint32_t resolution,
	std::uint32_t mipLevels)
{
	Rgba8Image mip0{};
	mip0.width = resolution;
	mip0.height = resolution;
	mip0.pixels.assign(static_cast<std::size_t>(resolution) * resolution * 4u, 0u);

	struct BladeDef
	{
		float baseX;
		float tipHeight;
		float bendX;
		float halfWidth;
		float tint;
	};

	// 22 varied, slightly arched grass blades fanning naturally from the base (v = 1 -> v = 0)
	constexpr std::array<BladeDef, 22> kBlades{ {
		{ 0.08f, 0.56f, -0.05f, 0.022f, 0.88f },
		{ 0.13f, 0.72f, -0.07f, 0.024f, 0.96f },
		{ 0.18f, 0.64f, -0.03f, 0.021f, 0.90f },
		{ 0.22f, 0.84f, -0.06f, 0.025f, 1.04f },
		{ 0.27f, 0.76f, -0.02f, 0.022f, 0.94f },
		{ 0.31f, 0.90f, -0.04f, 0.024f, 1.06f },
		{ 0.36f, 0.68f,  0.02f, 0.022f, 0.92f },
		{ 0.40f, 0.88f, -0.03f, 0.026f, 1.02f },
		{ 0.45f, 0.95f,  0.01f, 0.025f, 1.08f },
		{ 0.49f, 0.80f, -0.02f, 0.023f, 0.96f },
		{ 0.53f, 0.93f,  0.03f, 0.026f, 1.05f },
		{ 0.58f, 0.85f,  0.02f, 0.024f, 0.98f },
		{ 0.62f, 0.70f, -0.01f, 0.021f, 0.91f },
		{ 0.66f, 0.89f,  0.05f, 0.025f, 1.04f },
		{ 0.71f, 0.78f,  0.03f, 0.023f, 0.95f },
		{ 0.75f, 0.86f,  0.06f, 0.024f, 1.02f },
		{ 0.80f, 0.66f,  0.04f, 0.022f, 0.92f },
		{ 0.84f, 0.74f,  0.07f, 0.023f, 0.97f },
		{ 0.89f, 0.58f,  0.06f, 0.021f, 0.89f },
		{ 0.34f, 0.52f, -0.04f, 0.026f, 0.84f },
		{ 0.51f, 0.54f,  0.01f, 0.027f, 0.86f },
		{ 0.68f, 0.50f,  0.04f, 0.026f, 0.85f }
	} };

	const float invRes = 1.0f / static_cast<float>(resolution);
	for (std::uint32_t y = 0u; y < resolution; ++y) {
		const float v = (static_cast<float>(y) + 0.5f) * invRes;
		const float h = 1.0f - v; // 0 at ground root, 1 at top of card
		for (std::uint32_t x = 0u; x < resolution; ++x) {
			const float u = (static_cast<float>(x) + 0.5f) * invRes;

			float bestAlpha = 0.0f;
			float bestR = 0.34f;
			float bestG = 0.46f;
			float bestB = 0.24f;

			for (const BladeDef& b : kBlades) {
				if (h > b.tipHeight) {
					continue;
				}
				const float t = std::clamp(h / std::max(b.tipHeight, 0.05f), 0.0f, 1.0f);
				const float centerU = b.baseX + b.bendX * (t * t);
				const float halfW = b.halfWidth * (1.0f - 0.88f * std::pow(t, 1.25f));
				const float dist = std::abs(u - centerU);
				const float feather = 1.5f * invRes;
				if (dist <= halfW + feather) {
					const float cov = std::clamp((halfW + feather - dist) / std::max(feather * 2.0f, 1e-4f), 0.0f, 1.0f);
					if (cov > bestAlpha) {
						bestAlpha = cov;
						// Earthy root grading smoothly to natural Nordic meadow green tips
						const float r = (0.21f + 0.26f * t) * b.tint;
						const float g = (0.29f + 0.29f * t) * b.tint;
						const float bl = (0.14f + 0.16f * t) * b.tint;
						const float midRidge = 1.0f - 0.14f * std::clamp(dist / std::max(halfW, 1e-4f), 0.0f, 1.0f);
						bestR = r * midRidge;
						bestG = g * midRidge;
						bestB = bl * midRidge;
					}
				}
			}

			const std::size_t idx = (static_cast<std::size_t>(y) * resolution + x) * 4u;
			mip0.pixels[idx + 0u] = FloatToU8(bestR);
			mip0.pixels[idx + 1u] = FloatToU8(bestG);
			mip0.pixels[idx + 2u] = FloatToU8(bestB);
			mip0.pixels[idx + 3u] = FloatToU8(bestAlpha);
		}
	}

	FoliageMipOptions opts{};
	opts.alphaCutoff = 0.35f;
	opts.bc7Headroom = 0.02f;
	opts.dilationPasses = 8u;
	opts.transparentAlphaThreshold = 16u;
	opts.maxMipLevels = mipLevels;
	return GenerateCoveragePreservingMipChain(mip0, opts);
}

// Decodes a DDS byte stream on the background worker thread into a 256x256 RGBA8 image
// with coverage-preserving FoliageAlpha mips (zero render-thread hitch!).
[[nodiscard]] bool DecodeGrassDdsToMipChain(
	std::span<const std::uint8_t> ddsBytes,
	std::uint32_t targetRes,
	std::uint32_t targetMips,
	float alphaCutoff,
	const Rgba8Image& fallbackAlphaMask,
	std::vector<Rgba8Image>& outChain)
{
	outChain.clear();
	if (ddsBytes.empty() || targetRes == 0u) {
		return false;
	}

	DirectX::TexMetadata meta{};
	DirectX::ScratchImage src;
	if (FAILED(DirectX::LoadFromDDSMemory(
			ddsBytes.data(),
			ddsBytes.size(),
			DirectX::DDS_FLAGS_NONE,
			&meta,
			src))) {
		return false;
	}
	if (meta.width == 0u || meta.height == 0u || meta.mipLevels == 0u) {
		return false;
	}

	// Pick the highest mip whose dimensions are still >= targetRes so 2K/4K grass packs
	// avoid expensive full-res CPU decompression before downscaling to 256x256.
	std::size_t chosenMip = 0u;
	while (chosenMip + 1u < meta.mipLevels) {
		const DirectX::Image* nextImg = src.GetImage(chosenMip + 1u, 0u, 0u);
		if (!nextImg || nextImg->width < targetRes || nextImg->height < targetRes) {
			break;
		}
		++chosenMip;
	}

	const DirectX::Image* rawMip = src.GetImage(chosenMip, 0u, 0u);
	if (!rawMip || !rawMip->pixels) {
		return false;
	}

	DirectX::Image linearTagMip = *rawMip;
	linearTagMip.format = StripSrgbFormat(rawMip->format);

	DirectX::ScratchImage rgbaScratch;
	const DirectX::Image* rgbaImg = &linearTagMip;
	if (DirectX::IsCompressed(linearTagMip.format)) {
		if (FAILED(DirectX::Decompress(linearTagMip, DXGI_FORMAT_R8G8B8A8_UNORM, rgbaScratch))) {
			return false;
		}
		rgbaImg = rgbaScratch.GetImage(0u, 0u, 0u);
	} else if (linearTagMip.format != DXGI_FORMAT_R8G8B8A8_UNORM) {
		if (FAILED(DirectX::Convert(
				linearTagMip,
				DXGI_FORMAT_R8G8B8A8_UNORM,
				DirectX::TEX_FILTER_DEFAULT,
				DirectX::TEX_THRESHOLD_DEFAULT,
				rgbaScratch))) {
			return false;
		}
		rgbaImg = rgbaScratch.GetImage(0u, 0u, 0u);
	}
	if (!rgbaImg || !rgbaImg->pixels) {
		return false;
	}

	DirectX::ScratchImage resizedScratch;
	const DirectX::Image* finalImg = rgbaImg;
	if (rgbaImg->width != targetRes || rgbaImg->height != targetRes) {
		if (FAILED(DirectX::Resize(
				*rgbaImg,
				targetRes,
				targetRes,
				DirectX::TEX_FILTER_FANT,
				resizedScratch))) {
			return false;
		}
		finalImg = resizedScratch.GetImage(0u, 0u, 0u);
	}
	if (!finalImg || !finalImg->pixels || finalImg->width != targetRes || finalImg->height != targetRes) {
		return false;
	}

	Rgba8Image mip0{};
	mip0.width = targetRes;
	mip0.height = targetRes;
	mip0.pixels.resize(static_cast<std::size_t>(targetRes) * targetRes * 4u);
	const std::size_t dstRowBytes = static_cast<std::size_t>(targetRes) * 4u;
	for (std::uint32_t y = 0u; y < targetRes; ++y) {
		std::memcpy(
			mip0.pixels.data() + static_cast<std::size_t>(y) * dstRowBytes,
			finalImg->pixels + static_cast<std::size_t>(y) * finalImg->rowPitch,
			dstRowBytes);
	}

	// Guard against opaque/alpha-less mod textures drawing solid rectangular cards.
	if (ComputeAlphaCoverage(mip0, alphaCutoff) > 0.985f &&
		fallbackAlphaMask.IsValid() &&
		fallbackAlphaMask.width == targetRes &&
		fallbackAlphaMask.height == targetRes) {
		const std::size_t pxCount = static_cast<std::size_t>(targetRes) * targetRes;
		for (std::size_t i = 0u; i < pxCount; ++i) {
			mip0.pixels[i * 4u + 3u] = fallbackAlphaMask.pixels[i * 4u + 3u];
		}
	}

	FoliageMipOptions opts{};
	opts.alphaCutoff = std::clamp(alphaCutoff, 0.20f, 0.65f);
	opts.bc7Headroom = 0.02f;
	opts.dilationPasses = 8u;
	opts.transparentAlphaThreshold = 16u;
	opts.maxMipLevels = targetMips;
	outChain = GenerateCoveragePreservingMipChain(mip0, opts);
	return !outChain.empty();
}

// Extracts primary diffuse texture path, world mesh width/height from NIF AABB, and median vertex color.
void ExtractGrassSpeciesFromNif(
	const NifModel& model,
	float widthScale,
	float heightScale,
	std::string& outDiffusePath,
	float& outWidth,
	float& outHeight,
	std::uint32_t& outPackedMedianRgb,
	float& outAlphaCutoff)
{
	outDiffusePath.clear();
	outAlphaCutoff = 0.35f;

	for (const NifSubmesh& sm : model.submeshes) {
		if (!sm.material.textureSlots[0].empty()) {
			outDiffusePath = sm.material.textureSlots[0];
			if (sm.material.alphaTestEnabled && sm.material.alphaTestThreshold > 0.05f) {
				outAlphaCutoff = std::clamp(sm.material.alphaTestThreshold, 0.20f, 0.65f);
			}
			break;
		}
	}

	if (model.bounds.IsValid()) {
		const float dx = std::max(0.0f, model.bounds.max.x - model.bounds.min.x);
		const float dy = std::max(0.0f, model.bounds.max.y - model.bounds.min.y);
		const float dz = std::max(0.0f, model.bounds.max.z - model.bounds.min.z);
		const float rawW = std::max(dx, dy);
		if (std::isfinite(rawW) && rawW > 4.0f) {
			outWidth = std::clamp(rawW * std::clamp(widthScale, 0.25f, 3.0f), 14.0f, 220.0f);
		}
		if (std::isfinite(dz) && dz > 4.0f) {
			outHeight = std::clamp(dz * std::clamp(heightScale, 0.25f, 3.0f), 12.0f, 180.0f);
		}
	}

	// Compute median NIF vertex color (sampled up to 256 vertices) when vertex colors are enabled.
	std::vector<float> rs;
	std::vector<float> gs;
	std::vector<float> bs;
	rs.reserve(256u);
	gs.reserve(256u);
	bs.reserve(256u);

	for (const NifSubmesh& sm : model.submeshes) {
		if (!sm.material.vertexColorsEnabled || sm.vertices.empty()) {
			continue;
		}
		const std::size_t step = std::max<std::size_t>(1u, sm.vertices.size() / 128u);
		for (std::size_t i = 0u; i < sm.vertices.size() && rs.size() < 256u; i += step) {
			const Vec4& c = sm.vertices[i].color;
			if (std::isfinite(c.x) && std::isfinite(c.y) && std::isfinite(c.z)) {
				rs.push_back(std::clamp(c.x, 0.0f, 1.0f));
				gs.push_back(std::clamp(c.y, 0.0f, 1.0f));
				bs.push_back(std::clamp(c.z, 0.0f, 1.0f));
			}
		}
	}

	float medR = 1.0f;
	float medG = 1.0f;
	float medB = 1.0f;
	if (!rs.empty()) {
		const std::size_t mid = rs.size() / 2u;
		std::nth_element(rs.begin(), rs.begin() + static_cast<std::ptrdiff_t>(mid), rs.end());
		std::nth_element(gs.begin(), gs.begin() + static_cast<std::ptrdiff_t>(mid), gs.end());
		std::nth_element(bs.begin(), bs.begin() + static_cast<std::ptrdiff_t>(mid), bs.end());
		// Avoid crushing distant grass to pitch-black if a mod painted dark ambient vertex color at roots.
		const float maxCh = std::max({ rs[mid], gs[mid], bs[mid] });
		if (maxCh > 0.12f) {
			medR = std::clamp(rs[mid], 0.15f, 1.0f);
			medG = std::clamp(gs[mid], 0.15f, 1.0f);
			medB = std::clamp(bs[mid], 0.15f, 1.0f);
		}
	}

	outPackedMedianRgb = PackRgba8(medR, medG, medB, outAlphaCutoff);
}

[[nodiscard]] GpuGrassBlade ConvertCachedBladeToGpu(const CachedGrassBlade& src) noexcept
{
	GpuGrassBlade dst{};
	dst.posX = std::isfinite(src.posX) ? src.posX : 0.0f;
	dst.posY = std::isfinite(src.posY) ? src.posY : 0.0f;
	dst.posZ = std::isfinite(src.posZ) ? src.posZ : 0.0f;
	dst.yawRad = std::isfinite(src.yawRad) ? src.yawRad : 0.0f;
	dst.scale = (std::isfinite(src.scale) && src.scale > 0.05f) ? std::clamp(src.scale, 0.25f, 3.0f) : 1.0f;

	const Vec3 n = Normalize(
		{
			std::isfinite(src.normalX) ? src.normalX : 0.0f,
			std::isfinite(src.normalY) ? src.normalY : 0.0f,
			std::isfinite(src.normalZ) ? std::max(src.normalZ, 0.05f) : 1.0f
		},
		{ 0.0f, 0.0f, 1.0f });
	const float bright = (std::isfinite(src.tintBrightness) && src.tintBrightness > 0.05f)
		? std::clamp(src.tintBrightness, 0.35f, 1.65f)
		: 1.0f;
	dst.packedNormalFade = PackBladeNormalBrightnessFade(n.x, n.y, bright, 1.0f);

	const std::uint32_t spFlags = (static_cast<std::uint32_t>(src.flags) | kBladeFlagFromCache) & 0xFFFFu;
	dst.speciesAndFlags = static_cast<std::uint32_t>(src.speciesIndex) | (spFlags << 16u);

	const std::uint32_t seedHash = HashU32(
		std::bit_cast<std::uint32_t>(dst.posX) ^ (std::bit_cast<std::uint32_t>(dst.posY) * 2654435761u));
	const std::uint32_t windSeed = seedHash & 0xFFu;
	dst.packedSeedTint = 0x00FFFFFFu | (windSeed << 24u);
	return dst;
}
} // namespace

GpuDistantGrassManager::~GpuDistantGrassManager()
{
	StopWorker();
}

void GpuDistantGrassManager::StopWorker()
{
	if (worker_.joinable()) {
		worker_.request_stop();
		queueCv_.notify_all();
		worker_.join();
	}
	std::scoped_lock lk(queueMutex_);
	speciesPrepareQueue_.clear();
	speciesReadyQueue_.clear();
	cachedCellLoadQueue_.clear();
	cachedCellReadyQueue_.clear();
}

void GpuDistantGrassManager::SetupResources()
{
	auto* device = globals::d3d::device;
	if (!device) {
		return;
	}

	const bool staticOk = CreateStaticPipelineResources(device);
	const bool procOk = CreateProceduralBuffers(device);
	initialized_ = staticOk && procOk;

	logger::info(
		"[StreamLOD] M7 GpuDistantGrassManager SetupResources (ready={}, maxProcBlades={}, maxRenderedBlades={}, atlas={}x{}@{}max)",
		initialized_,
		kMaxProceduralBlades,
		kMaxRenderedBlades,
		kAtlasResolution,
		kAtlasResolution,
		kMaxAtlasSlices);
}

bool GpuDistantGrassManager::CreateStaticPipelineResources(ID3D11Device* device)
{
	if (!device) {
		return false;
	}

	try {
		if (!genParamsCB_) {
			genParamsCB_ = std::make_unique<ConstantBuffer>(
				ConstantBufferDesc<GrassGenParamsCB>(),
				"StreamLOD::GrassGenParamsCB");
		}
		if (!drawParamsCB_) {
			drawParamsCB_ = std::make_unique<ConstantBuffer>(
				ConstantBufferDesc<DistantGrassDrawParamsCB>(),
				"StreamLOD::DistantGrassDrawParamsCB");
		}
	} catch (...) {
		logger::error("[StreamLOD] M7 Failed to create distant grass constant buffers");
		return false;
	}

	if (!depthWriteStdZ_) {
		D3D11_DEPTH_STENCIL_DESC ds{};
		ds.DepthEnable = TRUE;
		ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, depthWriteStdZ_.put()))) {
			return false;
		}
		Util::SetResourceName(depthWriteStdZ_.get(), "StreamLOD::DistantGrassDepthStdZ");

		ds.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, depthWriteRevZ_.put()))) {
			return false;
		}
		Util::SetResourceName(depthWriteRevZ_.get(), "StreamLOD::DistantGrassDepthRevZ");
	}

	if (!rsDoubleSided_) {
		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		rs.CullMode = D3D11_CULL_NONE;
		rs.FrontCounterClockwise = TRUE;
		rs.DepthClipEnable = TRUE;
		if (FAILED(device->CreateRasterizerState(&rs, rsDoubleSided_.put()))) {
			return false;
		}
		Util::SetResourceName(rsDoubleSided_.get(), "StreamLOD::DistantGrassRS");
	}

	if (!opaqueBlendState_) {
		D3D11_BLEND_DESC bs{};
		bs.IndependentBlendEnable = FALSE;
		bs.RenderTarget[0].BlendEnable = FALSE;
		bs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(device->CreateBlendState(&bs, opaqueBlendState_.put()))) {
			return false;
		}
		Util::SetResourceName(opaqueBlendState_.get(), "StreamLOD::DistantGrassBlendOpaque");
	}

	if (!linearClampSampler_) {
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxAnisotropy = 1u;
		sd.MinLOD = 0.0f;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&sd, linearClampSampler_.put()))) {
			return false;
		}
		Util::SetResourceName(linearClampSampler_.get(), "StreamLOD::DistantGrassLinearClamp");
	}

	if (!anisoClampSampler_) {
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_ANISOTROPIC;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxAnisotropy = 4u;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		sd.MinLOD = 0.0f;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&sd, anisoClampSampler_.put()))) {
			return false;
		}
		Util::SetResourceName(anisoClampSampler_.get(), "StreamLOD::DistantGrassAnisoClamp");
	}

	if (!fallbackNeutralWhiteSRV_) {
		fallbackNeutralWhiteSRV_ = CreateSolidWhiteSRV(device);
	}

	return genParamsCB_ && drawParamsCB_ &&
	       depthWriteStdZ_ && depthWriteRevZ_ &&
	       rsDoubleSided_ && opaqueBlendState_ &&
	       linearClampSampler_ && anisoClampSampler_ &&
	       fallbackNeutralWhiteSRV_;
}

bool GpuDistantGrassManager::CreateProceduralBuffers(ID3D11Device* device)
{
	if (!device) {
		return false;
	}

	try {
		if (!renderedBladesBuf_) {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = kMaxRenderedBlades * static_cast<UINT>(sizeof(GpuGrassBlade));
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuGrassBlade);
			renderedBladesBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::DistantGrassBlades");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_UNKNOWN;
			srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvd.Buffer.FirstElement = 0u;
			srvd.Buffer.NumElements = kMaxRenderedBlades;
			renderedBladesBuf_->CreateSRV(srvd);

			D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
			uavd.Format = DXGI_FORMAT_UNKNOWN;
			uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavd.Buffer.FirstElement = 0u;
			uavd.Buffer.NumElements = kMaxRenderedBlades;
			renderedBladesBuf_->CreateUAV(uavd);
		}

		if (!indirectArgsBuf_ || !instanceCountUAV_) {
			instanceCountUAV_ = nullptr;
			indirectArgsBuf_.reset();

			DrawInstancedIndirectArgs initArgs{};
			initArgs.vertexCountPerInstance = 12u; // 2 crossed quads = 4 triangles = 12 vertices
			initArgs.instanceCount = 0u;
			initArgs.startVertexLocation = 0u;
			initArgs.startInstanceLocation = 0u;

			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = sizeof(DrawInstancedIndirectArgs);
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			D3D11_SUBRESOURCE_DATA initData{ &initArgs, 0u, 0u };
			indirectArgsBuf_ = std::make_unique<Buffer>(bd, &initData, "StreamLOD::DistantGrassIndirectArgs");

			// Window raw UAV onto element 1 (byte offset 4 = InstanceCount) so ClearUnorderedAccessViewUint
			// clears InstanceCount to 0 every frame without disturbing VertexCountPerInstance = 12 at element 0.
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
			uavd.Format = DXGI_FORMAT_R32_TYPELESS;
			uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavd.Buffer.FirstElement = 1u;
			uavd.Buffer.NumElements = 1u;
			uavd.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			if (FAILED(device->CreateUnorderedAccessView(
					indirectArgsBuf_->resource.get(),
					&uavd,
					instanceCountUAV_.put())) ||
				!instanceCountUAV_) {
				indirectArgsBuf_.reset();
				return false;
			}
			Util::SetResourceName(instanceCountUAV_.get(), "StreamLOD::DistantGrassInstanceCountUAV");
		}

		for (std::size_t i = 0u; i < countReadbackBufs_.size(); ++i) {
			if (!countReadbackBufs_[i]) {
				D3D11_BUFFER_DESC rbd{};
				rbd.ByteWidth = sizeof(std::uint32_t);
				rbd.Usage = D3D11_USAGE_STAGING;
				rbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				if (SUCCEEDED(device->CreateBuffer(&rbd, nullptr, countReadbackBufs_[i].put())) && countReadbackBufs_[i]) {
					Util::SetResourceName(countReadbackBufs_[i].get(), "StreamLOD::DistantGrassCountReadback");
				}
			}
		}
		readbackWriteIdx_ = 0u;
		readbackPrimed_ = false;
	} catch (...) {
		logger::error("[StreamLOD] M7 Failed to allocate procedural grass GPU buffers");
		renderedBladesBuf_.reset();
		indirectArgsBuf_.reset();
		instanceCountUAV_ = nullptr;
		return false;
	}

	return renderedBladesBuf_ != nullptr && indirectArgsBuf_ != nullptr && instanceCountUAV_ != nullptr;
}

void GpuDistantGrassManager::ClearPixelShaderCache()
{
	if (grassPSDeferred_) {
		grassPSDeferred_->Release();
		grassPSDeferred_ = nullptr;
	}
	if (grassPSForward_) {
		grassPSForward_->Release();
		grassPSForward_ = nullptr;
	}
}

void GpuDistantGrassManager::ClearShaderCache()
{
	if (generateCS_) {
		generateCS_->Release();
		generateCS_ = nullptr;
	}
	if (cullCachedCS_) {
		cullCachedCS_->Release();
		cullCachedCS_ = nullptr;
	}
	if (grassVS_) {
		grassVS_->Release();
		grassVS_ = nullptr;
	}
	ClearPixelShaderCache();
}

void GpuDistantGrassManager::Release()
{
	StopWorker();
	ClearShaderCache();

	atlasSRV_ = nullptr;
	atlasTex_ = nullptr;
	atlasSliceCapacity_ = 0u;
	nextAtlasSlice_ = 1u;
	diffusePathToSlice_.clear();

	speciesMetaCPU_.clear();
	speciesMetaDirty_ = false;
	speciesMetaBuf_.reset();
	materialLutBuf_.reset();
	terrainLayerCount_ = 0u;

	buildingMaskSRV_ = nullptr;
	buildingMaskTex_ = nullptr;
	buildingFootprintsRasterized_ = 0u;

	instanceCountUAV_ = nullptr;
	indirectArgsBuf_.reset();
	renderedBladesBuf_.reset();
	for (auto& rb : countReadbackBufs_) {
		rb = nullptr;
	}
	readbackWriteIdx_ = 0u;
	readbackPrimed_ = false;
	speciesDescsCPU_.clear();
	speciesQueuedFlags_.clear();

	cachedBladesBuf_.reset();
	activeCachedSlotsBuf_.reset();
	for (CachedCellSlot& slot : cachedSlots_) {
		slot = {};
	}
	cachedCellState_.clear();
	cachedCellsResidentCount_ = 0u;
	cachedBladesResidentCount_ = 0u;
	cachedCellLoader_ = nullptr;

	genParamsCB_.reset();
	drawParamsCB_.reset();
	depthWriteStdZ_ = nullptr;
	depthWriteRevZ_ = nullptr;
	rsDoubleSided_ = nullptr;
	opaqueBlendState_ = nullptr;
	linearClampSampler_ = nullptr;
	anisoClampSampler_ = nullptr;
	fallbackNeutralWhiteSRV_ = nullptr;

	vfs_.reset();
	worldReady_ = false;
	activeWorldspaceId_ = kInvalidFormId;
	speciesResident_.store(0u, std::memory_order_relaxed);
	usedCachedMode_.store(false, std::memory_order_relaxed);
	lastDrawCalls_.store(0u, std::memory_order_relaxed);
	lastEmittedBlades_.store(0u, std::memory_order_relaxed);
	initialized_ = false;
}

ID3D11ComputeShader* GpuDistantGrassManager::GetGenerateCS()
{
	if (!generateCS_) {
		generateCS_ = static_cast<ID3D11ComputeShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\GenerateDistantGrass.cs.hlsl", {}, "cs_5_0"));
		if (!generateCS_) {
			logger::error("[StreamLOD] M7 Failed to compile GenerateDistantGrass.cs.hlsl (procedural)");
		}
	}
	return generateCS_;
}

ID3D11ComputeShader* GpuDistantGrassManager::GetCullCachedCS()
{
	if (!cullCachedCS_) {
		const std::vector<std::pair<const char*, const char*>> defines{ { "CULL_CACHED_BLADES", "1" } };
		cullCachedCS_ = static_cast<ID3D11ComputeShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\GenerateDistantGrass.cs.hlsl", defines, "cs_5_0"));
		if (!cullCachedCS_) {
			logger::error("[StreamLOD] M7 Failed to compile GenerateDistantGrass.cs.hlsl (CULL_CACHED_BLADES)");
		}
	}
	return cullCachedCS_;
}

ID3D11VertexShader* GpuDistantGrassManager::GetGrassVS()
{
	if (!grassVS_) {
		std::vector<std::pair<const char*, const char*>> defines;
		host::AppendHostShaderDefines(defines, false, false);
		grassVS_ = static_cast<ID3D11VertexShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\DistantGrass.hlsl", defines, "vs_5_0"));
		if (!grassVS_) {
			logger::error("[StreamLOD] M7 Failed to compile DistantGrass.hlsl (vs_5_0)");
		}
	}
	return grassVS_;
}

ID3D11PixelShader* GpuDistantGrassManager::GetGrassPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? grassPSDeferred_ : grassPSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		host::AppendHostShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\DistantGrass.hlsl", defines, "ps_5_0"));
		if (!slot) {
			logger::error(
				"[StreamLOD] M7 Failed to compile DistantGrass.hlsl (ps_5_0, deferred={}, reverseZ={})",
				deferredPass,
				reverseZ);
		}
	}
	return slot;
}

bool GpuDistantGrassManager::AllocateSpeciesAtlas(
	ID3D11Device* device,
	ID3D11DeviceContext* /*ctx*/,
	std::uint32_t sliceCapacity)
{
	atlasSRV_ = nullptr;
	atlasTex_ = nullptr;
	atlasSliceCapacity_ = 0u;
	nextAtlasSlice_ = 1u;
	diffusePathToSlice_.clear();

	if (!device) {
		return false;
	}

	const std::uint32_t clampedSlices = std::clamp(sliceCapacity, 2u, kMaxAtlasSlices);
	const auto fallbackChain = BuildProceduralFallbackGrassMipChain(kAtlasResolution, kAtlasMipLevels);
	if (fallbackChain.size() < kAtlasMipLevels) {
		return false;
	}

	// Pre-fill all slices with the procedural green-blade fallback mip chain at zero extra RAM cost
	// so rendering is 100% stall-free from Frame 1 before async species NIF/DDS uploads complete.
	std::vector<D3D11_SUBRESOURCE_DATA> initSubres(static_cast<std::size_t>(clampedSlices) * kAtlasMipLevels);
	for (std::uint32_t slice = 0u; slice < clampedSlices; ++slice) {
		for (std::uint32_t mip = 0u; mip < kAtlasMipLevels; ++mip) {
			const Rgba8Image& img = fallbackChain[mip];
			const UINT subIdx = D3D11CalcSubresource(mip, slice, kAtlasMipLevels);
			initSubres[subIdx].pSysMem = img.pixels.data();
			initSubres[subIdx].SysMemPitch = img.width * 4u;
			initSubres[subIdx].SysMemSlicePitch = img.width * img.height * 4u;
		}
	}

	D3D11_TEXTURE2D_DESC td{};
	td.Width = kAtlasResolution;
	td.Height = kAtlasResolution;
	td.MipLevels = kAtlasMipLevels;
	td.ArraySize = clampedSlices;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1u;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	if (FAILED(device->CreateTexture2D(&td, initSubres.data(), atlasTex_.put())) || !atlasTex_) {
		logger::error("[StreamLOD] M7 Failed to create grass species Texture2DArray ({} slices)", clampedSlices);
		return false;
	}
	Util::SetResourceName(atlasTex_.get(), "StreamLOD::DistantGrassSpeciesAtlas");

	D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
	srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
	srvd.Texture2DArray.MostDetailedMip = 0u;
	srvd.Texture2DArray.MipLevels = kAtlasMipLevels;
	srvd.Texture2DArray.FirstArraySlice = 0u;
	srvd.Texture2DArray.ArraySize = clampedSlices;

	if (FAILED(device->CreateShaderResourceView(atlasTex_.get(), &srvd, atlasSRV_.put())) || !atlasSRV_) {
		atlasTex_ = nullptr;
		return false;
	}
	Util::SetResourceName(atlasSRV_.get(), "StreamLOD::DistantGrassSpeciesAtlasSRV");

	atlasSliceCapacity_ = clampedSlices;
	return true;
}

bool GpuDistantGrassManager::RasterizeBuildingMask(
	ID3D11Device* device,
	const DistantGrassWorldInput& input)
{
	buildingMaskSRV_ = nullptr;
	buildingMaskTex_ = nullptr;
	buildingFootprintsRasterized_ = 0u;

	if (!device) {
		return false;
	}

	const float extentX = std::max(1.0f, input.atlasExtentX);
	const float extentY = std::max(1.0f, input.atlasExtentY);
	const std::uint32_t maskW = std::clamp(
		static_cast<std::uint32_t>(std::ceil(extentX / kBuildingMaskTexelWorldUnits)),
		1u,
		kMaxBuildingMaskDim);
	const std::uint32_t maskH = std::clamp(
		static_cast<std::uint32_t>(std::ceil(extentY / kBuildingMaskTexelWorldUnits)),
		1u,
		kMaxBuildingMaskDim);

	std::vector<std::uint8_t> mask(static_cast<std::size_t>(maskW) * maskH, 0u);

	const float invExtentX = 1.0f / extentX;
	const float invExtentY = 1.0f / extentY;
	const float fW = static_cast<float>(maskW);
	const float fH = static_cast<float>(maskH);
	std::uint32_t rasterized = 0u;

	for (const GrassBuildingFootprint& fp : input.buildingFootprints) {
		if (!std::isfinite(fp.minX) || !std::isfinite(fp.minY) ||
			!std::isfinite(fp.maxX) || !std::isfinite(fp.maxY) ||
			fp.maxX < fp.minX || fp.maxY < fp.minY) {
			continue;
		}

		const float u0 = (fp.minX - kBuildingPadWorldUnits - input.atlasMinX) * invExtentX;
		const float u1 = (fp.maxX + kBuildingPadWorldUnits - input.atlasMinX) * invExtentX;
		const float v0 = (fp.minY - kBuildingPadWorldUnits - input.atlasMinY) * invExtentY;
		const float v1 = (fp.maxY + kBuildingPadWorldUnits - input.atlasMinY) * invExtentY;
		if (u1 < 0.0f || u0 > 1.0f || v1 < 0.0f || v0 > 1.0f) {
			continue;
		}

		const auto tx0 = static_cast<std::uint32_t>(std::clamp(static_cast<int>(std::floor(u0 * fW)), 0, static_cast<int>(maskW) - 1));
		const auto tx1 = static_cast<std::uint32_t>(std::clamp(static_cast<int>(std::floor(u1 * fW)), 0, static_cast<int>(maskW) - 1));
		const auto ty0 = static_cast<std::uint32_t>(std::clamp(static_cast<int>(std::floor(v0 * fH)), 0, static_cast<int>(maskH) - 1));
		const auto ty1 = static_cast<std::uint32_t>(std::clamp(static_cast<int>(std::floor(v1 * fH)), 0, static_cast<int>(maskH) - 1));

		const std::size_t spanX = static_cast<std::size_t>(tx1 - tx0) + 1u;
		for (std::uint32_t ty = ty0; ty <= ty1; ++ty) {
			std::memset(mask.data() + static_cast<std::size_t>(ty) * maskW + tx0, 255, spanX);
		}
		++rasterized;
	}

	D3D11_TEXTURE2D_DESC td{};
	td.Width = maskW;
	td.Height = maskH;
	td.MipLevels = 1u;
	td.ArraySize = 1u;
	td.Format = DXGI_FORMAT_R8_UNORM;
	td.SampleDesc.Count = 1u;
	td.Usage = D3D11_USAGE_IMMUTABLE;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	D3D11_SUBRESOURCE_DATA init{ mask.data(), maskW, maskW * maskH };
	if (FAILED(device->CreateTexture2D(&td, &init, buildingMaskTex_.put())) || !buildingMaskTex_) {
		logger::error("[StreamLOD] M7 Failed to create building exclusion mask ({}x{})", maskW, maskH);
		return false;
	}
	Util::SetResourceName(buildingMaskTex_.get(), "StreamLOD::DistantGrassBuildingMask");

	if (FAILED(device->CreateShaderResourceView(buildingMaskTex_.get(), nullptr, buildingMaskSRV_.put())) || !buildingMaskSRV_) {
		buildingMaskTex_ = nullptr;
		return false;
	}
	Util::SetResourceName(buildingMaskSRV_.get(), "StreamLOD::DistantGrassBuildingMaskSRV");

	buildingFootprintsRasterized_ = rasterized;
	return true;
}

bool GpuDistantGrassManager::EnsureCachedRingBuffer(ID3D11Device* device)
{
	if (!device) {
		return false;
	}
	if (cachedBladesBuf_ && activeCachedSlotsBuf_) {
		return true;
	}

	try {
		if (!cachedBladesBuf_) {
			constexpr std::uint32_t totalBlades = kMaxCachedCells * kMaxBladesPerCachedCell;
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = totalBlades * static_cast<UINT>(sizeof(GpuGrassBlade));
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuGrassBlade);
			cachedBladesBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::DistantGrassCachedBlades");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_UNKNOWN;
			srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvd.Buffer.FirstElement = 0u;
			srvd.Buffer.NumElements = totalBlades;
			cachedBladesBuf_->CreateSRV(srvd);
		}

		if (!activeCachedSlotsBuf_) {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = kMaxCachedCells * static_cast<UINT>(sizeof(GpuActiveCachedSlot));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuActiveCachedSlot);
			activeCachedSlotsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::DistantGrassActiveCachedSlots");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_UNKNOWN;
			srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvd.Buffer.FirstElement = 0u;
			srvd.Buffer.NumElements = kMaxCachedCells;
			activeCachedSlotsBuf_->CreateSRV(srvd);
		}
	} catch (...) {
		logger::error("[StreamLOD] M7 Failed to allocate NGIO .cgid cached grass ring buffer");
		cachedBladesBuf_.reset();
		activeCachedSlotsBuf_.reset();
		return false;
	}

	return cachedBladesBuf_ != nullptr && activeCachedSlotsBuf_ != nullptr;
}

bool GpuDistantGrassManager::BeginWorldspace(
	ID3D11Device* device,
	std::shared_ptr<const VirtualFileSystem> vfs,
	WorldspaceId worldspaceId,
	const DistantGrassWorldInput& input)
{
	StopWorker();

	worldReady_ = false;
	activeWorldspaceId_ = kInvalidFormId;
	atlasSRV_ = nullptr;
	atlasTex_ = nullptr;
	atlasSliceCapacity_ = 0u;
	nextAtlasSlice_ = 1u;
	diffusePathToSlice_.clear();

	speciesMetaCPU_.clear();
	speciesMetaDirty_ = false;
	speciesMetaBuf_.reset();
	materialLutBuf_.reset();
	terrainLayerCount_ = 0u;

	buildingMaskSRV_ = nullptr;
	buildingMaskTex_ = nullptr;
	buildingFootprintsRasterized_ = 0u;

	for (CachedCellSlot& slot : cachedSlots_) {
		slot = {};
	}
	cachedCellState_.clear();
	cachedCellsResidentCount_ = 0u;
	cachedBladesResidentCount_ = 0u;
	cachedCellLoader_ = nullptr;
	speciesResident_.store(0u, std::memory_order_relaxed);
	usedCachedMode_.store(false, std::memory_order_relaxed);
	lastDrawCalls_.store(0u, std::memory_order_relaxed);

	if (!device) {
		return false;
	}
	if (!initialized_) {
		SetupResources();
		if (!initialized_) {
			return false;
		}
	}

	if (input.species.empty() && !input.cachedCellLoader) {
		return false;
	}

	vfs_ = std::move(vfs);
	cachedCellLoader_ = input.cachedCellLoader;

	const std::uint32_t sliceNeed = static_cast<std::uint32_t>(std::min<std::size_t>(
		input.species.size() + 1u,
		kMaxAtlasSlices));
	if (!AllocateSpeciesAtlas(device, nullptr, std::max(2u, sliceNeed))) {
		return false;
	}

	if (!RasterizeBuildingMask(device, input)) {
		return false;
	}

	// Build initial GPU species metadata table (every species starts on Slice 0 fallback until async upload).
	const std::size_t speciesCount = std::max<std::size_t>(1u, input.species.size());
	speciesMetaCPU_.resize(speciesCount);
	for (std::size_t i = 0u; i < input.species.size(); ++i) {
		const GrassSpeciesDesc& desc = input.species[i];
		GpuGrassSpeciesMeta& meta = speciesMetaCPU_[i];
		const float wScale = std::clamp(desc.widthScale, 0.25f, 3.0f);
		const float hScale = std::clamp(desc.heightScale, 0.25f, 3.0f);
		meta.meshWidth = 48.0f * wScale;
		meta.meshHeight = 42.0f * (desc.uniformScaling ? wScale : hScale);

		const float minDeg = std::clamp(desc.minSlopeDeg, 0.0f, 89.0f);
		const float maxDeg = std::clamp(std::max(desc.maxSlopeDeg, minDeg + 1.0f), 1.0f, 90.0f);
		meta.minSlopeCos = std::cos(minDeg * kDegToRad);
		meta.maxSlopeCos = std::cos(maxDeg * kDegToRad);

		meta.densityWeight = (desc.density > 0.0f) ? std::clamp(0.45f + desc.density / 80.0f, 0.45f, 1.0f) : 0.0f;
		meta.atlasSlice = 0u; // Procedural green-blade fallback until real DDS uploads
		meta.flags =
			(desc.fitToSlope ? kSpeciesFlagFitToSlope : 0u) |
			(desc.uniformScaling ? kSpeciesFlagUniformScaling : 0u) |
			(desc.underwater ? kSpeciesFlagUnderwater : 0u);
		meta.packedMedianRgb = 0x59FFFFFFu; // Neutral white + 0.35 alpha cutoff
	}

	// Build terrain LTEX -> GRAS species lookup table.
	const std::size_t layerCount = std::max<std::size_t>(1u, input.terrainLayers.size());
	std::vector<GpuGrassMaterialLutEntry> lutCPU(layerCount);
	for (std::size_t m = 0u; m < input.terrainLayers.size(); ++m) {
		const GrassTerrainLayerLink& link = input.terrainLayers[m];
		GpuGrassMaterialLutEntry& entry = lutCPU[m];
		if (link.isRoadOrExclusion) {
			entry.flags = kLutFlagRoadOrExclusion;
			continue;
		}

		std::array<std::uint16_t, 4> validIdx{ 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu };
		std::array<float, 4> validW{ 0.0f, 0.0f, 0.0f, 0.0f };
		std::uint32_t nValid = 0u;
		float wSum = 0.0f;

		for (std::uint32_t k = 0u; k < 4u; ++k) {
			const std::uint16_t spIdx = link.speciesIndices[k];
			const float w = link.speciesWeights[k];
			if (spIdx < input.species.size() && std::isfinite(w) && w > 1e-5f) {
				validIdx[nValid] = spIdx;
				validW[nValid] = w;
				wSum += w;
				++nValid;
			}
		}

		if (nValid > 0u && wSum > 1e-5f) {
			entry.packedSpecies01 = static_cast<std::uint32_t>(validIdx[0]) | (static_cast<std::uint32_t>(validIdx[1]) << 16u);
			entry.packedSpecies23 = static_cast<std::uint32_t>(validIdx[2]) | (static_cast<std::uint32_t>(validIdx[3]) << 16u);
			entry.flags = kLutFlagHasValidSpecies;
			float accum = 0.0f;
			for (std::uint32_t k = 0u; k < 4u; ++k) {
				if (k < nValid) {
					accum += validW[k] / wSum;
					entry.speciesCdf[k] = (k + 1u == nValid) ? 1.0f : accum;
				} else {
					entry.speciesCdf[k] = 2.0f;
				}
			}
		}
	}

	try {
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = static_cast<UINT>(speciesMetaCPU_.size() * sizeof(GpuGrassSpeciesMeta));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuGrassSpeciesMeta);
			D3D11_SUBRESOURCE_DATA init{ speciesMetaCPU_.data(), 0u, 0u };
			speciesMetaBuf_ = std::make_unique<Buffer>(bd, &init, "StreamLOD::DistantGrassSpeciesMeta");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_UNKNOWN;
			srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvd.Buffer.FirstElement = 0u;
			srvd.Buffer.NumElements = static_cast<UINT>(speciesMetaCPU_.size());
			speciesMetaBuf_->CreateSRV(srvd);
		}

		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = static_cast<UINT>(lutCPU.size() * sizeof(GpuGrassMaterialLutEntry));
			bd.Usage = D3D11_USAGE_IMMUTABLE;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuGrassMaterialLutEntry);
			D3D11_SUBRESOURCE_DATA init{ lutCPU.data(), 0u, 0u };
			materialLutBuf_ = std::make_unique<Buffer>(bd, &init, "StreamLOD::DistantGrassMaterialLut");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_UNKNOWN;
			srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvd.Buffer.FirstElement = 0u;
			srvd.Buffer.NumElements = static_cast<UINT>(lutCPU.size());
			materialLutBuf_->CreateSRV(srvd);
		}
	} catch (...) {
		logger::error("[StreamLOD] M7 Failed to upload grass species/material LUT GPU buffers");
		speciesMetaBuf_.reset();
		materialLutBuf_.reset();
		return false;
	}

	terrainLayerCount_ = static_cast<std::uint32_t>(input.terrainLayers.size());
	activeWorldspaceId_ = worldspaceId;
	worldReady_ = true;

	const std::uint64_t gen = generation_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	speciesDescsCPU_ = input.species;
	speciesQueuedFlags_.assign(input.species.size(), 0u);
	lastEmittedBlades_.store(0u, std::memory_order_relaxed);
	readbackPrimed_ = false;

	// Only prioritize GRAS species actually referenced by this worldspace's terrain LTEX layers
	// (~40-120 species in Tamriel instead of all 896 across DLCs/other worlds!) so real textures
	// and optional .cgid cells become resident almost immediately.
	std::vector<std::uint8_t> referencedByTerrain(input.species.size(), 0u);
	for (const GrassTerrainLayerLink& link : input.terrainLayers) {
		if (link.isRoadOrExclusion) {
			continue;
		}
		for (std::uint16_t spIdx : link.speciesIndices) {
			if (spIdx < referencedByTerrain.size()) {
				referencedByTerrain[spIdx] = 1u;
			}
		}
	}

	bool needWorker = static_cast<bool>(cachedCellLoader_);
	std::size_t queuedTerrainSpecies = 0u;
	if (vfs_) {
		std::scoped_lock lk(queueMutex_);
		for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(input.species.size()); ++i) {
			if (referencedByTerrain[i] && !input.species[i].modelPath.empty()) {
				SpeciesPrepareJob job{};
				job.generation = gen;
				job.speciesIndex = i;
				job.modelPath = input.species[i].modelPath;
				job.widthScale = input.species[i].widthScale;
				job.heightScale = input.species[i].uniformScaling
					? input.species[i].widthScale
					: input.species[i].heightScale;
				speciesPrepareQueue_.push_back(std::move(job));
				speciesQueuedFlags_[i] = 1u;
				++queuedTerrainSpecies;
				needWorker = true;
			}
		}
	}

	if (needWorker) {
		worker_ = std::jthread([this](std::stop_token st) { WorkerLoop(st); });
	}

	logger::info(
		"[StreamLOD] M7 Distant Grass ready for worldspace 0x{:08X}: {} species ({} active terrain species), {} terrain layers, {} building footprints, cgidLoader={}",
		worldspaceId,
		input.species.size(),
		queuedTerrainSpecies,
		input.terrainLayers.size(),
		buildingFootprintsRasterized_,
		cachedCellLoader_ ? "active" : "procedural-only");
	return true;
}

void GpuDistantGrassManager::WorkerLoop(std::stop_token st)
{
	NifLoader nifLoader;
	const auto fallbackChain = BuildProceduralFallbackGrassMipChain(kAtlasResolution, 1u);
	const Rgba8Image fallbackMask = !fallbackChain.empty() ? fallbackChain[0] : Rgba8Image{};
	std::unordered_map<std::string, bool> decodedDiffuseSeen;
	std::uint64_t seenGen = 0u;
	bool preferCellNext = false;

	while (!st.stop_requested()) {
		SpeciesPrepareJob speciesJob{};
		CachedCellLoadJob cellJob{};
		bool hasSpeciesJob = false;
		bool hasCellJob = false;

		{
			std::unique_lock lk(queueMutex_);
			queueCv_.wait(lk, st, [&]() {
				return !speciesPrepareQueue_.empty() || !cachedCellLoadQueue_.empty();
			});
			if (st.stop_requested()) {
				break;
			}
			// Interleave .cgid cached cell loading with grass species atlas decoding so neither starves!
			if (preferCellNext && !cachedCellLoadQueue_.empty()) {
				cellJob = cachedCellLoadQueue_.front();
				cachedCellLoadQueue_.pop_front();
				hasCellJob = true;
			} else if (!speciesPrepareQueue_.empty()) {
				speciesJob = std::move(speciesPrepareQueue_.front());
				speciesPrepareQueue_.pop_front();
				hasSpeciesJob = true;
			} else if (!cachedCellLoadQueue_.empty()) {
				cellJob = cachedCellLoadQueue_.front();
				cachedCellLoadQueue_.pop_front();
				hasCellJob = true;
			}
			preferCellNext = !preferCellNext;
		}

		const std::uint64_t liveGen = generation_.load(std::memory_order_acquire);
		if (seenGen != liveGen) {
			decodedDiffuseSeen.clear();
			seenGen = liveGen;
		}

		if (hasSpeciesJob) {
			if (speciesJob.generation != liveGen || !vfs_) {
				continue;
			}

			ReadySpeciesUpload ready{};
			ready.generation = speciesJob.generation;
			ready.speciesIndex = speciesJob.speciesIndex;
			ready.meshWidth = 48.0f * std::clamp(speciesJob.widthScale, 0.25f, 3.0f);
			ready.meshHeight = 42.0f * std::clamp(speciesJob.heightScale, 0.25f, 3.0f);
			ready.packedMedianRgb = 0x59FFFFFFu;

			const auto modelOpt = nifLoader.LoadFromVfs(*vfs_, speciesJob.modelPath, nullptr);
			if (modelOpt && !modelOpt->submeshes.empty()) {
				std::string diffPath;
				float alphaCutoff = 0.35f;
				ExtractGrassSpeciesFromNif(
					*modelOpt,
					speciesJob.widthScale,
					speciesJob.heightScale,
					diffPath,
					ready.meshWidth,
					ready.meshHeight,
					ready.packedMedianRgb,
					alphaCutoff);

				if (!diffPath.empty()) {
					const std::string key = NormalizePathKey(diffPath);
					ready.diffusePath = key;
					// Deduplicate CPU DDS decompression when multiple GRAS forms share the same diffuse atlas.
					if (decodedDiffuseSeen.find(key) == decodedDiffuseSeen.end()) {
						if (auto ddsOpt = vfs_->ReadFile(diffPath)) {
							if (DecodeGrassDdsToMipChain(
									*ddsOpt,
									kAtlasResolution,
									kAtlasMipLevels,
									alphaCutoff,
									fallbackMask,
									ready.mipChain)) {
								decodedDiffuseSeen.emplace(key, true);
							}
						}
					}
				}
			}

			if (speciesJob.generation == generation_.load(std::memory_order_acquire)) {
				std::scoped_lock lk(queueMutex_);
				speciesReadyQueue_.push_back(std::move(ready));
			}
		} else if (hasCellJob) {
			if (cellJob.generation != liveGen || !cachedCellLoader_) {
				continue;
			}

			ReadyCachedCellUpload ready{};
			ready.generation = cellJob.generation;
			ready.cell = cellJob.cell;

			std::vector<CachedGrassBlade> rawBlades;
			bool ok = false;
			try {
				ok = cachedCellLoader_(cellJob.cell.x, cellJob.cell.y, rawBlades);
			} catch (...) {
				ok = false;
			}

			if (ok && !rawBlades.empty()) {
				ready.hasData = true;
				const std::size_t n = rawBlades.size();
				if (n <= kMaxBladesPerCachedCell) {
					ready.blades.reserve(n);
					for (const CachedGrassBlade& b : rawBlades) {
						ready.blades.push_back(ConvertCachedBladeToGpu(b));
					}
				} else {
					// Uniform deterministic subsampling across the full cell preserves coverage cleanly.
					ready.blades.reserve(kMaxBladesPerCachedCell);
					const double stride = static_cast<double>(n) / static_cast<double>(kMaxBladesPerCachedCell);
					for (std::uint32_t i = 0u; i < kMaxBladesPerCachedCell; ++i) {
						const std::size_t srcIdx = std::min(
							n - 1u,
							static_cast<std::size_t>(static_cast<double>(i) * stride));
						ready.blades.push_back(ConvertCachedBladeToGpu(rawBlades[srcIdx]));
					}
				}
			}

			if (cellJob.generation == generation_.load(std::memory_order_acquire)) {
				std::scoped_lock lk(queueMutex_);
				cachedCellReadyQueue_.push_back(std::move(ready));
			}
		}
	}
}

void GpuDistantGrassManager::FlushSpeciesMetaBuffer(ID3D11DeviceContext* ctx)
{
	if (!ctx || !speciesMetaDirty_ || !speciesMetaBuf_ || speciesMetaCPU_.empty()) {
		return;
	}
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (SUCCEEDED(ctx->Map(speciesMetaBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) && mapped.pData) {
		std::memcpy(mapped.pData, speciesMetaCPU_.data(), speciesMetaCPU_.size() * sizeof(GpuGrassSpeciesMeta));
		ctx->Unmap(speciesMetaBuf_->resource.get(), 0u);
		speciesMetaDirty_ = false;
	}
}

std::uint32_t GpuDistantGrassManager::SelectOrEvictCachedSlot(const CellCoord& cell, const Vec3& cameraPos)
{
	// 1. Reuse existing slot if cell is already resident.
	if (const auto it = cachedCellState_.find(cell); it != cachedCellState_.end() && it->second >= 0) {
		return static_cast<std::uint32_t>(it->second);
	}

	// 2. Prefer any unoccupied slot.
	for (std::uint32_t s = 0u; s < kMaxCachedCells; ++s) {
		if (!cachedSlots_[s].occupied) {
			return s;
		}
	}

	// 3. Evict the slot furthest from the camera (weighted with LRU age so active cells are never churned).
	std::uint32_t victim = 0u;
	double bestScore = -1.0;
	for (std::uint32_t s = 0u; s < kMaxCachedCells; ++s) {
		const CachedCellSlot& slot = cachedSlots_[s];
		const float cx = (static_cast<float>(slot.cell.x) + 0.5f) * kCellSize;
		const float cy = (static_cast<float>(slot.cell.y) + 0.5f) * kCellSize;
		const double dx = static_cast<double>(cx - cameraPos.x);
		const double dy = static_cast<double>(cy - cameraPos.y);
		const double distSq = dx * dx + dy * dy;
		const double age = static_cast<double>(frameCounter_ > slot.lastUsedFrame ? (frameCounter_ - slot.lastUsedFrame) : 0u);
		const double score = distSq + age * (4096.0 * 4096.0 * 0.25);
		if (score > bestScore) {
			bestScore = score;
			victim = s;
		}
	}

	const CachedCellSlot& oldSlot = cachedSlots_[victim];
	if (oldSlot.occupied) {
		cachedCellState_.erase(oldSlot.cell);
		if (cachedCellsResidentCount_ > 0u) {
			--cachedCellsResidentCount_;
		}
		if (cachedBladesResidentCount_ >= oldSlot.bladeCount) {
			cachedBladesResidentCount_ -= oldSlot.bladeCount;
		} else {
			cachedBladesResidentCount_ = 0u;
		}
		cachedSlots_[victim] = {};
	}
	return victim;
}

void GpuDistantGrassManager::RequestCachedCellsAround(const Vec3& cameraPos, float maxDistance)
{
	if (!cachedCellLoader_ || !worldReady_) {
		return;
	}

	const CellCoord camCell = WorldToCell(cameraPos);
	const std::int32_t radiusCells = std::clamp(
		static_cast<std::int32_t>(std::ceil(std::max(maxDistance, 4096.0f) * kInvCellSize)),
		1,
		6);

	struct CellCand
	{
		CellCoord cell;
		std::int32_t distSq;
	};
	std::vector<CellCand> missing;
	missing.reserve(64u);

	for (std::int32_t dy = -radiusCells; dy <= radiusCells; ++dy) {
		for (std::int32_t dx = -radiusCells; dx <= radiusCells; ++dx) {
			const std::int32_t d2 = dx * dx + dy * dy;
			if (d2 > (radiusCells + 1) * (radiusCells + 1)) {
				continue;
			}
			const CellCoord c{ camCell.x + dx, camCell.y + dy };
			if (cachedCellState_.find(c) == cachedCellState_.end()) {
				missing.push_back({ c, d2 });
			}
		}
	}

	if (missing.empty()) {
		return;
	}

	std::sort(missing.begin(), missing.end(), [](const CellCand& a, const CellCand& b) {
		return a.distSq < b.distSq;
	});

	const std::uint64_t liveGen = generation_.load(std::memory_order_acquire);
	const std::size_t submitCount = std::min<std::size_t>(missing.size(), kCachedCellRequestBudgetPerFrame);
	{
		std::scoped_lock lk(queueMutex_);
		for (std::size_t i = 0u; i < submitCount; ++i) {
			cachedCellState_.emplace(missing[i].cell, -1); // Marked queued
			cachedCellLoadQueue_.push_back({ liveGen, missing[i].cell });
		}
	}
	queueCv_.notify_one();
}

bool GpuDistantGrassManager::Tick(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	std::uint32_t maxUploadsPerFrame)
{
	if (!device || !ctx || !IsReady()) {
		return false;
	}

	const std::uint32_t budget = std::max(1u, maxUploadsPerFrame);
	const std::uint64_t curGen = generation_.load(std::memory_order_acquire);
	bool anyUploaded = false;
	std::uint32_t uploaded = 0u;

	// 1. Drain budgeted ready grass species cross-card atlas uploads.
	while (uploaded < budget) {
		ReadySpeciesUpload job{};
		{
			std::scoped_lock lk(queueMutex_);
			if (speciesReadyQueue_.empty()) {
				break;
			}
			job = std::move(speciesReadyQueue_.front());
			speciesReadyQueue_.pop_front();
		}

		if (job.generation != curGen || job.speciesIndex >= speciesMetaCPU_.size()) {
			continue;
		}

		GpuGrassSpeciesMeta& meta = speciesMetaCPU_[job.speciesIndex];
		meta.meshWidth = job.meshWidth;
		meta.meshHeight = job.meshHeight;
		meta.packedMedianRgb = job.packedMedianRgb;

		std::uint32_t assignedSlice = 0u;
		if (!job.diffusePath.empty()) {
			if (const auto it = diffusePathToSlice_.find(job.diffusePath); it != diffusePathToSlice_.end()) {
				assignedSlice = it->second;
			} else if (!job.mipChain.empty() && atlasTex_ && nextAtlasSlice_ < atlasSliceCapacity_) {
				assignedSlice = nextAtlasSlice_++;
				const std::uint32_t mips = std::min<std::uint32_t>(
					static_cast<std::uint32_t>(job.mipChain.size()),
					kAtlasMipLevels);
				for (std::uint32_t mip = 0u; mip < mips; ++mip) {
					const Rgba8Image& img = job.mipChain[mip];
					if (!img.IsValid()) {
						continue;
					}
					const UINT subres = D3D11CalcSubresource(mip, assignedSlice, kAtlasMipLevels);
					ctx->UpdateSubresource(
						atlasTex_.get(),
						subres,
						nullptr,
						img.pixels.data(),
						img.width * 4u,
						img.width * img.height * 4u);
				}
				diffusePathToSlice_.emplace(job.diffusePath, assignedSlice);
				anyUploaded = true;
			}
		}

		meta.atlasSlice = assignedSlice;
		meta.flags |= kSpeciesFlagResident;
		speciesMetaDirty_ = true;
		speciesResident_.fetch_add(1u, std::memory_order_relaxed);
		++uploaded;
	}

	FlushSpeciesMetaBuffer(ctx);

	// 2. Drain budgeted optional NGIO `.cgid` cached cell uploads into the bounded GPU ring buffer.
	std::uint32_t cellUploads = 0u;
	while (cellUploads < budget) {
		ReadyCachedCellUpload job{};
		{
			std::scoped_lock lk(queueMutex_);
			if (cachedCellReadyQueue_.empty()) {
				break;
			}
			job = std::move(cachedCellReadyQueue_.front());
			cachedCellReadyQueue_.pop_front();
		}

		if (job.generation != curGen) {
			continue;
		}

		if (!job.hasData || job.blades.empty()) {
			cachedCellState_[job.cell] = -2; // Absent -> procedural scatter handles seamlessly
			continue;
		}

		if (!EnsureCachedRingBuffer(device)) {
			break;
		}

		const std::uint32_t slotIdx = SelectOrEvictCachedSlot(job.cell, lastCameraPos_);
		const std::uint32_t bladeCount = static_cast<std::uint32_t>(
			std::min<std::size_t>(job.blades.size(), kMaxBladesPerCachedCell));

		const UINT byteStart = slotIdx * kMaxBladesPerCachedCell * static_cast<UINT>(sizeof(GpuGrassBlade));
		const UINT byteSize = bladeCount * static_cast<UINT>(sizeof(GpuGrassBlade));
		D3D11_BOX box{};
		box.left = byteStart;
		box.right = byteStart + byteSize;
		box.top = 0u;
		box.bottom = 1u;
		box.front = 0u;
		box.back = 1u;
		ctx->UpdateSubresource(cachedBladesBuf_->resource.get(), 0u, &box, job.blades.data(), 0u, 0u);

		CachedCellSlot& slot = cachedSlots_[slotIdx];
		if (slot.occupied) {
			if (cachedBladesResidentCount_ >= slot.bladeCount) {
				cachedBladesResidentCount_ -= slot.bladeCount;
			}
		} else {
			++cachedCellsResidentCount_;
		}
		slot.cell = job.cell;
		slot.bladeCount = bladeCount;
		slot.lastUsedFrame = frameCounter_;
		slot.occupied = true;
		cachedBladesResidentCount_ += bladeCount;
		cachedCellState_[job.cell] = static_cast<std::int32_t>(slotIdx);

		// Enqueue any grass species referenced by this .cgid cell that wasn't already queued.
		if (vfs_ && !speciesDescsCPU_.empty()) {
			bool anyNewSpecies = false;
			std::scoped_lock lk(queueMutex_);
			for (std::uint32_t bi = 0u; bi < bladeCount; ++bi) {
				const std::uint32_t spIdx = job.blades[bi].speciesAndFlags & 0xFFFFu;
				if (spIdx < speciesQueuedFlags_.size() && !speciesQueuedFlags_[spIdx] &&
					!speciesDescsCPU_[spIdx].modelPath.empty()) {
					SpeciesPrepareJob sjob{};
					sjob.generation = curGen;
					sjob.speciesIndex = spIdx;
					sjob.modelPath = speciesDescsCPU_[spIdx].modelPath;
					sjob.widthScale = speciesDescsCPU_[spIdx].widthScale;
					sjob.heightScale = speciesDescsCPU_[spIdx].uniformScaling
						? speciesDescsCPU_[spIdx].widthScale
						: speciesDescsCPU_[spIdx].heightScale;
					speciesPrepareQueue_.push_back(std::move(sjob));
					speciesQueuedFlags_[spIdx] = 1u;
					anyNewSpecies = true;
				}
			}
			if (anyNewSpecies) {
				queueCv_.notify_one();
			}
		}

		anyUploaded = true;
		++cellUploads;
	}

	return anyUploaded;
}

bool GpuDistantGrassManager::GenerateAndRender(
	ID3D11DeviceContext* ctx,
	const DistantGrassRenderInput& input)
{
	if (!ctx || !IsReady() || !input.renderParamsCB) {
		lastDrawCalls_.store(0u, std::memory_order_relaxed);
		return false;
	}
	if (input.densityScale <= 0.001f || input.bladeHeightScale <= 0.001f || input.maxDistance <= input.minDistance + 32.0f) {
		lastDrawCalls_.store(0u, std::memory_order_relaxed);
		return false;
	}

	ID3D11VertexShader* vs = GetGrassVS();
	ID3D11PixelShader* ps = GetGrassPS(input.deferredPass, input.reverseZ);
	ID3D11ComputeShader* genCS = GetGenerateCS();
	if (!vs || !ps || !genCS) {
		lastDrawCalls_.store(0u, std::memory_order_relaxed);
		return false;
	}

	ID3D11Buffer* perFrameCB = input.perFrameCBOverride
		? input.perFrameCBOverride
		: (globals::game::perFrame.get() ? *globals::game::perFrame.get() : nullptr);
	if (!perFrameCB) {
		lastDrawCalls_.store(0u, std::memory_order_relaxed);
		return false;
	}

	FlushSpeciesMetaBuffer(ctx);

	++frameCounter_;
	lastCameraPos_ = input.cameraPos;

	const float minDist = std::max(0.0f, input.minDistance);
	const float maxDist = std::max(minDist + 256.0f, input.maxDistance);
	const float fadeWidth = std::max(64.0f, input.fadeWidth);

	// 1. Optionally request nearby NGIO .cgid cells and collect visible resident cached slots.
	std::vector<GpuActiveCachedSlot> activeCachedSlots;
	std::uint32_t cachedMask[8]{};
	const CellCoord camCell = WorldToCell(input.cameraPos);
	const std::int32_t cachedOriginX = camCell.x - 8;
	const std::int32_t cachedOriginY = camCell.y - 8;

	const bool useCached = input.preferCachedCgid && static_cast<bool>(cachedCellLoader_);
	if (useCached) {
		RequestCachedCellsAround(input.cameraPos, maxDist);

		if (cachedCellsResidentCount_ > 0u && cachedBladesBuf_ && activeCachedSlotsBuf_) {
			activeCachedSlots.reserve(cachedCellsResidentCount_);
			const float maxCellDist = maxDist + kCellSize * 0.75f;
			const float maxCellDistSq = maxCellDist * maxCellDist;

			for (std::uint32_t s = 0u; s < kMaxCachedCells; ++s) {
				CachedCellSlot& slot = cachedSlots_[s];
				if (!slot.occupied || slot.bladeCount == 0u) {
					continue;
				}

				const std::int32_t lx = slot.cell.x - cachedOriginX;
				const std::int32_t ly = slot.cell.y - cachedOriginY;
				if (lx >= 0 && lx < 16 && ly >= 0 && ly < 16) {
					const std::uint32_t bit = static_cast<std::uint32_t>(ly * 16 + lx);
					cachedMask[bit >> 5u] |= (1u << (bit & 31u));
					slot.lastUsedFrame = frameCounter_;
				}

				// Coarse cell XY distance & frustum cull before GPU compaction dispatch.
				const float minX = static_cast<float>(slot.cell.x) * kCellSize;
				const float minY = static_cast<float>(slot.cell.y) * kCellSize;
				const float cx = minX + kCellSize * 0.5f;
				const float cy = minY + kCellSize * 0.5f;
				const float dx = cx - input.cameraPos.x;
				const float dy = cy - input.cameraPos.y;
				if ((dx * dx + dy * dy) > maxCellDistSq) {
					continue;
				}
				if (input.enableFrustumCull) {
					Aabb cellBox{};
					cellBox.min = { minX, minY, std::min(input.minHeight, input.cameraPos.z - 8192.0f) };
					cellBox.max = { minX + kCellSize, minY + kCellSize, std::max(input.maxHeight, input.cameraPos.z + 8192.0f) };
					if (!input.frustum.IntersectsAabb(cellBox)) {
						continue;
					}
				}
				activeCachedSlots.push_back({ s, slot.bladeCount, slot.cell.x, slot.cell.y });
			}
		}
	}

	const bool canRunProcedural =
		input.srvHeightmap != nullptr &&
		input.srvWorldNormal != nullptr &&
		input.srvVertexColor != nullptr &&
		input.srvQuadPalettes != nullptr &&
		input.srvSplatWeights != nullptr &&
		input.atlasWidth >= 2u &&
		input.atlasHeight >= 2u &&
		input.quadsX > 0u &&
		input.quadsY > 0u &&
		input.splatWidth > 0u &&
		input.splatHeight > 0u &&
		terrainLayerCount_ > 0u;

	const bool canRunCached = !activeCachedSlots.empty() && cachedBladesBuf_ && activeCachedSlotsBuf_;
	if (!canRunProcedural && !canRunCached) {
		usedCachedMode_.store(false, std::memory_order_relaxed);
		lastDrawCalls_.store(0u, std::memory_order_relaxed);
		return false;
	}

	// 2. Populate GrassGenParamsCB (forward-biased, world-snapped grid origin guarantees ZERO swimming!).
	const float cellSpacing = std::max(32.0f, (1.55f * maxDist) / static_cast<float>(kProceduralGridDim));
	float fwdX = input.cameraForward.x;
	float fwdY = input.cameraForward.y;
	const float fwdLenSq = fwdX * fwdX + fwdY * fwdY;
	if (fwdLenSq > 1e-4f) {
		const float invL = 1.0f / std::sqrt(fwdLenSq);
		fwdX *= invL;
		fwdY *= invL;
	} else {
		fwdX = 0.0f;
		fwdY = 0.0f;
	}
	const float centerX = input.cameraPos.x + fwdX * (maxDist * 0.30f);
	const float centerY = input.cameraPos.y + fwdY * (maxDist * 0.30f);
	const std::int32_t baseGridX = static_cast<std::int32_t>(std::floor(centerX / cellSpacing)) - static_cast<std::int32_t>(kProceduralGridDim / 2u);
	const std::int32_t baseGridY = static_cast<std::int32_t>(std::floor(centerY / cellSpacing)) - static_cast<std::int32_t>(kProceduralGridDim / 2u);

	const float extentX = std::max(1.0f, input.atlasExtentX);
	const float extentY = std::max(1.0f, input.atlasExtentY);
	const float heightRange = std::max(1.0f, input.maxHeight - input.minHeight);

	GrassGenParamsCB genCB{};
	for (std::size_t p = 0u; p < 6u; ++p) {
		genCB.frustumPlanes[p][0] = input.frustum.planes[p].x;
		genCB.frustumPlanes[p][1] = input.frustum.planes[p].y;
		genCB.frustumPlanes[p][2] = input.frustum.planes[p].z;
		genCB.frustumPlanes[p][3] = input.frustum.planes[p].w;
	}
	genCB.cameraPos[0] = input.cameraPos.x;
	genCB.cameraPos[1] = input.cameraPos.y;
	genCB.cameraPos[2] = input.cameraPos.z;
	genCB.cameraPos[3] = cellSpacing;
	genCB.gridBaseCoord[0] = baseGridX;
	genCB.gridBaseCoord[1] = baseGridY;
	genCB.gridDim = kProceduralGridDim;
	genCB.maxOutputBlades = kMaxRenderedBlades;

	genCB.atlasWorldMin[0] = input.atlasMinX;
	genCB.atlasWorldMin[1] = input.atlasMinY;
	genCB.atlasInvWorldSize[0] = 1.0f / extentX;
	genCB.atlasInvWorldSize[1] = 1.0f / extentY;

	genCB.atlasTexSize[0] = static_cast<float>(std::max(1u, input.atlasWidth));
	genCB.atlasTexSize[1] = static_cast<float>(std::max(1u, input.atlasHeight));
	genCB.atlasInvTexSize[0] = 1.0f / genCB.atlasTexSize[0];
	genCB.atlasInvTexSize[1] = 1.0f / genCB.atlasTexSize[1];

	genCB.quadsX = std::max(1u, input.quadsX);
	genCB.quadsY = std::max(1u, input.quadsY);
	genCB.splatInvTexSize[0] = 1.0f / static_cast<float>(std::max(1u, input.splatWidth));
	genCB.splatInvTexSize[1] = 1.0f / static_cast<float>(std::max(1u, input.splatHeight));

	genCB.minHeight = input.minHeight;
	genCB.heightRange = heightRange;
	genCB.defaultWaterHeight = input.defaultWaterHeight;
	genCB.densityScale = std::clamp(input.densityScale, 0.0f, 3.0f);

	genCB.minDistance = minDist;
	genCB.maxDistance = maxDist;
	genCB.fadeWidth = fadeWidth;
	genCB.bladeHeightScale = std::clamp(input.bladeHeightScale, 0.1f, 3.0f);

	genCB.activeGridOrigin[0] = input.activeCells.originCellX;
	genCB.activeGridOrigin[1] = input.activeCells.originCellY;
	genCB.activeGridLength = input.activeCells.gridLength;
	genCB.genFlags =
		(input.enableFrustumCull ? kGenFlagFrustumCull : 0u) |
		((input.enableActiveCellCull && input.activeCells.valid && input.activeCells.gridLength > 0u) ? kGenFlagActiveCellCull : 0u) |
		(buildingMaskSRV_ ? kGenFlagHasBuildingMask : 0u) |
		(canRunCached ? kGenFlagHasCachedCells : 0u) |
		(input.cellFadeCB ? kGenFlagHasCellFadeCB : 0u);

	genCB.activeMaskLo = input.activeCells.MaskLo();
	genCB.activeMaskHi = input.activeCells.MaskHi();
	genCB.speciesCount = static_cast<std::uint32_t>(speciesMetaCPU_.size());
	genCB.terrainLayerCount = terrainLayerCount_;

	genCB.cachedGridOrigin[0] = cachedOriginX;
	genCB.cachedGridOrigin[1] = cachedOriginY;
	genCB.cachedSlotStride = kMaxBladesPerCachedCell;
	genCB.activeCachedSlotCount = static_cast<std::uint32_t>(activeCachedSlots.size());
	for (std::size_t i = 0u; i < 8u; ++i) {
		genCB.cachedCellMask[i] = cachedMask[i];
	}
	genParamsCB_->Update(genCB);

	// 3. Reset DrawInstancedIndirect::InstanceCount to 0 on GPU (preserves VertexCountPerInstance = 12).
	const UINT clearZero[4]{ 0u, 0u, 0u, 0u };
	ctx->ClearUnorderedAccessViewUint(instanceCountUAV_.get(), clearZero);

	// Unbind VS SRVs first to prevent any D3D11 SRV->UAV hazard on renderedBladesBuf_.
	ID3D11ShaderResourceView* nullVs2[2]{ nullptr, nullptr };
	ctx->VSSetShaderResources(0, 2, nullVs2);

	ID3D11UnorderedAccessView* csUAVs[2]{
		renderedBladesBuf_->uav.get(),
		instanceCountUAV_.get()
	};
	ctx->CSSetUnorderedAccessViews(0, 2, csUAVs, nullptr);

	ID3D11Buffer* csCBs[2]{ genParamsCB_->CB(), input.cellFadeCB };
	ctx->CSSetConstantBuffers(0, 2, csCBs);
	ctx->CSSetConstantBuffers(12, 1, &perFrameCB);

	ID3D11SamplerState* csSamps[1]{ linearClampSampler_.get() };
	ctx->CSSetSamplers(0, 1, csSamps);

	// 4a. Dispatch 1: World-snapped GPU procedural scatter (skips any cell covered by resident .cgid cache).
	if (canRunProcedural) {
		ID3D11ShaderResourceView* csSRVs[8]{
			input.srvHeightmap,
			input.srvWorldNormal,
			input.srvVertexColor,
			input.srvQuadPalettes,
			input.srvSplatWeights,
			buildingMaskSRV_.get(),
			materialLutBuf_->srv.get(),
			speciesMetaBuf_->srv.get()
		};
		ctx->CSSetShader(genCS, nullptr, 0);
		ctx->CSSetShaderResources(0, 8, csSRVs);
		ctx->Dispatch(kProceduralGroupDim, kProceduralGroupDim, 1u);
	}

	// 4b. Dispatch 2 (optional): Compact visible NGIO .cgid cached blades into the exact same output buffer.
	bool ranCached = false;
	if (canRunCached) {
		if (ID3D11ComputeShader* cullCachedCS = GetCullCachedCS()) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(ctx->Map(activeCachedSlotsBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) && mapped.pData) {
				std::memcpy(
					mapped.pData,
					activeCachedSlots.data(),
					activeCachedSlots.size() * sizeof(GpuActiveCachedSlot));
				ctx->Unmap(activeCachedSlotsBuf_->resource.get(), 0u);

				ID3D11ShaderResourceView* cachedSRVs[2]{
					cachedBladesBuf_->srv.get(),
					activeCachedSlotsBuf_->srv.get()
				};
				ctx->CSSetShader(cullCachedCS, nullptr, 0);
				ctx->CSSetShaderResources(8, 2, cachedSRVs);
				const std::uint32_t groupsX = (kMaxBladesPerCachedCell + kCachedCellGroupThreads - 1u) / kCachedCellGroupThreads;
				ctx->Dispatch(groupsX, static_cast<UINT>(activeCachedSlots.size()), 1u);
				ranCached = true;
			}
		}
	}

	// Unbind CS UAVs & SRVs before binding renderedBladesBuf_ as VS SRV (zero D3D11 hazard!).
	ID3D11UnorderedAccessView* nullUAVs[2]{ nullptr, nullptr };
	ID3D11ShaderResourceView* nullCsSRVs[10]{};
	ctx->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
	ctx->CSSetShaderResources(0, 10, nullCsSRVs);
	ctx->CSSetShader(nullptr, nullptr, 0);

	// 5. Render all surviving procedural + cached grass clumps in ONE DrawInstancedIndirect call!
	DistantGrassDrawParamsCB drawCB{};
	drawCB.atlasWorldMin[0] = input.atlasMinX;
	drawCB.atlasWorldMin[1] = input.atlasMinY;
	drawCB.atlasInvWorldSize[0] = 1.0f / extentX;
	drawCB.atlasInvWorldSize[1] = 1.0f / extentY;
	drawCB.atlasTexSize[0] = genCB.atlasTexSize[0];
	drawCB.atlasTexSize[1] = genCB.atlasTexSize[1];
	drawCB.atlasInvTexSize[0] = genCB.atlasInvTexSize[0];
	drawCB.atlasInvTexSize[1] = genCB.atlasInvTexSize[1];
	drawCB.bladeHeightScale = std::clamp(input.bladeHeightScale, 0.1f, 3.0f);
	drawCB.bladeWidthScale = 2.0f;
	drawCB.windStrength = std::clamp(input.windStrength, 0.0f, 3.0f);
	drawCB.defaultAlphaCutoff = 0.35f;
	drawCB.speciesCount = static_cast<std::uint32_t>(speciesMetaCPU_.size());
	drawCB.maxBlades = kMaxRenderedBlades;
	drawCB.grassFlags =
		(input.srvMacroAlbedo ? kGrassDrawFlagHasMacroAlbedo : 0u) |
		(input.srvVertexColor ? kGrassDrawFlagHasVertexColor : 0u) |
		(input.reverseZ ? kGrassDrawFlagReverseZ : 0u);
	drawParamsCB_->Update(drawCB);

	ID3D11Buffer* permutationCB = (globals::state && globals::state->permutationCB)
		? globals::state->permutationCB->CB()
		: nullptr;
	ID3D11Buffer* sharedDataCB = (globals::state && globals::state->sharedDataCB)
		? globals::state->sharedDataCB->CB()
		: nullptr;
	ID3D11Buffer* featureDataCB = (globals::state && globals::state->featureDataCB)
		? globals::state->featureDataCB->CB()
		: nullptr;

	ID3D11Buffer* vsCBs[3]{ input.renderParamsCB, drawParamsCB_->CB(), input.cellFadeCB };
	ID3D11Buffer* psCBs[2]{ input.renderParamsCB, drawParamsCB_->CB() };
	ID3D11Buffer* hostPSCBs[3]{ permutationCB, sharedDataCB, featureDataCB };

	ID3D11ShaderResourceView* vsSRVs[2]{
		renderedBladesBuf_->srv.get(),
		speciesMetaBuf_->srv.get()
	};
	ID3D11ShaderResourceView* psSRVs[3]{
		atlasSRV_.get(),
		input.srvMacroAlbedo ? input.srvMacroAlbedo : fallbackNeutralWhiteSRV_.get(),
		input.srvVertexColor ? input.srvVertexColor : fallbackNeutralWhiteSRV_.get()
	};
	ID3D11SamplerState* psSamps[2]{
		anisoClampSampler_.get(),
		linearClampSampler_.get()
	};

	const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	const bool manualReverseDS = input.reverseZ && !host::HostAutoFlipsDepthStencilState();

	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->RSSetState(rsDoubleSided_.get());
	ctx->OMSetBlendState(opaqueBlendState_.get(), blendFactor, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(manualReverseDS ? depthWriteRevZ_.get() : depthWriteStdZ_.get(), 0u);

	ctx->VSSetShader(vs, nullptr, 0);
	ctx->VSSetConstantBuffers(0, 3, vsCBs);
	if (sharedDataCB) {
		ctx->VSSetConstantBuffers(5, 1, &sharedDataCB);
	}
	ctx->VSSetConstantBuffers(12, 1, &perFrameCB);
	ctx->VSSetShaderResources(0, 2, vsSRVs);

	ctx->PSSetShader(ps, nullptr, 0);
	ctx->PSSetConstantBuffers(0, 2, psCBs);
	ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
	ctx->PSSetConstantBuffers(12, 1, &perFrameCB);
	ctx->PSSetShaderResources(0, 3, psSRVs);
	ctx->PSSetSamplers(0, 2, psSamps);

	ctx->DrawInstancedIndirect(indirectArgsBuf_->resource.get(), 0u);

	// Non-blocking 2-frame ring readback of IndirectArgs.InstanceCount (4 bytes @ offset 4).
	if (countReadbackBufs_[0] && countReadbackBufs_[1]) {
		const std::uint32_t writeIdx = readbackWriteIdx_ & 1u;
		const std::uint32_t readIdx = writeIdx ^ 1u;
		if (readbackPrimed_) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(ctx->Map(countReadbackBufs_[readIdx].get(), 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) && mapped.pData) {
				std::uint32_t emitted = 0u;
				std::memcpy(&emitted, mapped.pData, sizeof(std::uint32_t));
				ctx->Unmap(countReadbackBufs_[readIdx].get(), 0u);
				lastEmittedBlades_.store(std::min(emitted, kMaxRenderedBlades), std::memory_order_relaxed);
			}
		}
		D3D11_BOX srcBox{ 4u, 0u, 0u, 8u, 1u, 1u };
		ctx->CopySubresourceRegion(countReadbackBufs_[writeIdx].get(), 0u, 0u, 0u, 0u, indirectArgsBuf_->resource.get(), 0u, &srcBox);
		readbackWriteIdx_ = readIdx;
		readbackPrimed_ = true;
	}

	// Clean up bindings so downstream passes never see stale grass SRVs.
	ID3D11ShaderResourceView* nullPs3[3]{ nullptr, nullptr, nullptr };
	ctx->VSSetShaderResources(0, 2, nullVs2);
	ctx->PSSetShaderResources(0, 3, nullPs3);
	ctx->VSSetShader(nullptr, nullptr, 0);
	ctx->PSSetShader(nullptr, nullptr, 0);

	usedCachedMode_.store(ranCached, std::memory_order_relaxed);
	lastDrawCalls_.store(1u, std::memory_order_relaxed);
	return true;
}

DistantGrassStats GpuDistantGrassManager::GetStats() const noexcept
{
	return {
		static_cast<std::uint32_t>(speciesMetaCPU_.size()),
		speciesResident_.load(std::memory_order_relaxed),
		cachedCellsResidentCount_,
		cachedBladesResidentCount_,
		buildingFootprintsRasterized_,
		usedCachedMode_.load(std::memory_order_relaxed),
		lastDrawCalls_.load(std::memory_order_relaxed),
		lastEmittedBlades_.load(std::memory_order_relaxed)
	};
}

} // namespace streamlod::adapter
