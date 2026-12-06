#include "GpuTerrainManager.h"

#include <DirectXTex.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>

#include "streamlod/PathUtf8.h"

namespace streamlod::adapter
{
namespace
{
constexpr std::uint16_t kRvtInvalidSlice = 0xFFFFu;
constexpr std::uint64_t kProvisionalWaitFrames = 90u; // Wait up to ~1.5s for streaming DDS before provisional bake
constexpr std::uint32_t kClipmapSectorGrid = 8u;      // 8x8 = 64 sectors per clipmap ring for fine-grained frustum culling
constexpr std::uint32_t kMaxHeightmapMips = 5u;       // Levels 0..4 (128u -> 2048u land-aware heightmap pyramid)

[[nodiscard]] std::uint32_t SanitizeGridSize(std::uint32_t n) noexcept
{
	if (n >= 384u) return 512u;
	if (n >= 192u) return 256u;
	return 128u;
}

[[nodiscard]] std::uint32_t ComputeRequiredRingCount(std::uint32_t gridSize, float baseGridSpacing) noexcept
{
	// Ensure outer ring half-extent spans >= 524,288 world units (~128 cells radius = entire Tamriel + Red Mountain).
	constexpr float kTargetHalfExtent = 524288.0f;
	const float halfN = static_cast<float>(gridSize) * 0.5f;
	std::uint32_t levels = 3u;
	while (levels < 8u && (halfN * baseGridSpacing * static_cast<float>(1u << (levels - 1u))) < kTargetHalfExtent) {
		++levels;
	}
	return levels;
}

[[nodiscard]] std::uint32_t SanitizePageResolution(std::uint32_t res) noexcept
{
	if (res >= 512u) return 512u;
	if (res >= 256u) return 256u;
	return 128u;
}

[[nodiscard]] TerrainConfig SanitizeConfig(TerrainConfig cfg) noexcept
{
	cfg.gridSize = SanitizeGridSize(cfg.gridSize);
	cfg.baseGridSpacing = std::clamp(cfg.baseGridSpacing, 64.0f, 512.0f);
	cfg.numLevels = std::clamp(ComputeRequiredRingCount(cfg.gridSize, cfg.baseGridSpacing), 3u, 8u);
	cfg.rvtPageResolution = SanitizePageResolution(cfg.rvtPageResolution);
	cfg.rvtPageCount = std::clamp(cfg.rvtPageCount, 32u, 512u);
	cfg.rvtGutterTexels = std::clamp(cfg.rvtGutterTexels, 0u, cfg.rvtPageResolution / 8u);
	cfg.cellsPerRvtTile = std::clamp(cfg.cellsPerRvtTile, 1u, 4u);
	cfg.nearRvtPageResolution = SanitizePageResolution(cfg.nearRvtPageResolution);
	cfg.nearRvtPageCount = std::clamp(cfg.nearRvtPageCount, 16u, 256u);
	cfg.macroAtlasMode = std::min(cfg.macroAtlasMode, 3u);
	cfg.maxMacroChunksPerFrame = std::clamp(cfg.maxMacroChunksPerFrame, 1u, 16u);
	cfg.maxPagesBakedPerFrame = std::clamp(cfg.maxPagesBakedPerFrame, 1u, 16u);
	cfg.maxTexUploadsPerFrame = std::clamp(cfg.maxTexUploadsPerFrame, 1u, 32u);
	cfg.maxLayerTexDim = std::clamp(cfg.maxLayerTexDim, 128u, 1024u);
	cfg.textureRepeatsPerCell = std::clamp(cfg.textureRepeatsPerCell, 1.0f, 64.0f);
	cfg.detailNormalStrength = std::clamp(cfg.detailNormalStrength, 0.0f, 2.0f);
	cfg.macroNoiseStrength = std::clamp(cfg.macroNoiseStrength, 0.0f, 0.35f);
	cfg.microDetailStrength = std::clamp(cfg.microDetailStrength, 0.0f, 1.5f);
	cfg.activeCellMargin = std::clamp(cfg.activeCellMargin, 0.0f, 512.0f);
	cfg.activeCellSkirtDepress = std::clamp(cfg.activeCellSkirtDepress, 0.0f, 128.0f);
	cfg.atlasSamplesPerCell = (cfg.atlasSamplesPerCell >= 32u) ? 32u : ((cfg.atlasSamplesPerCell >= 16u) ? 16u : 8u);
	return cfg;
}

[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateSolid1x1SRV(
	ID3D11Device* device,
	std::uint32_t rgba8,
	const char* debugName)
{
	if (!device) {
		return nullptr;
	}
	D3D11_TEXTURE2D_DESC td{};
	td.Width = 1u;
	td.Height = 1u;
	td.MipLevels = 1u;
	td.ArraySize = 1u;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1u;
	td.Usage = D3D11_USAGE_IMMUTABLE;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA init{ &rgba8, 4u, 4u };
	winrt::com_ptr<ID3D11Texture2D> tex;
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	if (SUCCEEDED(device->CreateTexture2D(&td, &init, tex.put())) && tex) {
		Util::SetResourceName(tex.get(), debugName);
		(void)device->CreateShaderResourceView(tex.get(), nullptr, srv.put());
	}
	return srv;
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
	// down to <= maxDim (e.g. 512px) to save 4x-16x VRAM while preserving full hardware mip chain.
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

	// Strip _SRGB (CREATETEX_IGNORE_SRGB) so TruePBR BC7_UNORM_SRGB and vanilla BC1/BC3/BC7_UNORM
	// textures deliver consistent sRGB texels to TerrainRvtBake.hlsl, and TerrainClipmap.hlsl
	// linearizes sRGB -> working lighting space exactly once.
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

// Returns true if the entire expanded world-space AABB [minX..maxX] x [minY..maxY] lies strictly
// inside fully-attached (fade == 0) cells of `activeCells`.
[[nodiscard]] bool IsBoxStrictlyInsideAttachedCells(
	const ActiveCellGrid& activeCells,
	float minX,
	float minY,
	float maxX,
	float maxY) noexcept
{
	if (!activeCells.valid || activeCells.gridLength == 0u || activeCells.attachedMask == 0ull) {
		return false;
	}
	const CellCoord cMin = WorldToCell(minX, minY);
	const CellCoord cMax = WorldToCell(maxX, maxY);
	const std::int32_t gridEndX = activeCells.originCellX + static_cast<std::int32_t>(activeCells.gridLength) - 1;
	const std::int32_t gridEndY = activeCells.originCellY + static_cast<std::int32_t>(activeCells.gridLength) - 1;
	if (cMin.x < activeCells.originCellX || cMax.x > gridEndX ||
		cMin.y < activeCells.originCellY || cMax.y > gridEndY) {
		return false;
	}
	for (std::int32_t cy = cMin.y; cy <= cMax.y; ++cy) {
		for (std::int32_t cx = cMin.x; cx <= cMax.x; ++cx) {
			if (!activeCells.IsCellAttached(cx, cy)) {
				return false;
			}
		}
	}
	return true;
}

[[nodiscard]] bool IsWaterHeightValid(const WorldTerrainAtlas& atlas) noexcept
{
	// Bit-level NaN/Inf check immune to /fp:fast optimization.
	const std::uint32_t bits = std::bit_cast<std::uint32_t>(atlas.defaultWaterHeight);
	if ((bits & 0x7F800000u) == 0x7F800000u) {
		return false;
	}
	// Guard against Skyrim sentinel values (e.g. -FLT_MAX / 2.14e9 when a worldspace has no ocean).
	if (std::abs(atlas.defaultWaterHeight) > 500000.0f) {
		return false;
	}
	return atlas.defaultWaterHeight > (atlas.minHeight - 8192.0f) &&
	       atlas.defaultWaterHeight < (atlas.maxHeight + 8192.0f);
}
} // namespace

GpuTerrainManager::~GpuTerrainManager()
{
	StopWorkers();
}

void GpuTerrainManager::SetupResources(const TerrainConfig& config)
{
	config_ = SanitizeConfig(config);
	diskCache_ = std::make_unique<DiskCache>(config_.ddcRoot, WorldTerrainAtlas::kFormatVersion);

	auto* device = globals::d3d::device;
	if (!device) {
		return;
	}

	const bool staticOk = CreateStaticPipelineResources(device);
	const bool ibOk = BuildClipmapIndexBuffers(device);
	const bool rvtOk = AllocateRvtPagePools(device);
	initialized_ = staticOk && ibOk && rvtOk;

	logger::info(
		"[StreamLOD] M2 GpuTerrainManager SetupResources (ready={}, rings={}, grid={}x{}, farRvt={}x{}@{}, nearRvt={}x{}@{} [{}])",
		initialized_,
		config_.numLevels,
		config_.gridSize,
		config_.gridSize,
		farRvt_.poolRes,
		farRvt_.poolRes,
		farRvt_.poolCount,
		nearRvt_.poolRes,
		nearRvt_.poolRes,
		nearRvt_.poolCount,
		nearRvt_.IsPoolAllocated() ? "enabled" : "off");
}

bool GpuTerrainManager::CreateStaticPipelineResources(ID3D11Device* device)
{
	if (!terrainParamsCB_) {
		terrainParamsCB_ = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<TerrainParamsCB>(),
			"StreamLOD::TerrainParamsCB");
	}
	if (!rvtBakeCB_) {
		rvtBakeCB_ = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<TerrainRvtBakeCB>(),
			"StreamLOD::TerrainRvtBakeCB");
	}

	if (!dsStateStandardZ_) {
		D3D11_DEPTH_STENCIL_DESC ds{};
		ds.DepthEnable = TRUE;
		ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, dsStateStandardZ_.put()))) return false;
		Util::SetResourceName(dsStateStandardZ_.get(), "StreamLOD::Terrain_DS_StandardZ");

		ds.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, dsStateReverseZ_.put()))) return false;
		Util::SetResourceName(dsStateReverseZ_.get(), "StreamLOD::Terrain_DS_ReverseZ");

		ds.DepthEnable = FALSE;
		ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
		if (FAILED(device->CreateDepthStencilState(&ds, dsStateDisabled_.put()))) return false;
		Util::SetResourceName(dsStateDisabled_.get(), "StreamLOD::Terrain_DS_Disabled");
	}

	if (!rsStateSolid_) {
		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		rs.CullMode = D3D11_CULL_BACK;
		rs.FrontCounterClockwise = TRUE;
		rs.DepthClipEnable = TRUE;
		if (FAILED(device->CreateRasterizerState(&rs, rsStateSolid_.put()))) return false;
		Util::SetResourceName(rsStateSolid_.get(), "StreamLOD::Terrain_RS_Solid");

		rs.CullMode = D3D11_CULL_NONE;
		if (FAILED(device->CreateRasterizerState(&rs, rsStateDoubleSided_.put()))) return false;
		Util::SetResourceName(rsStateDoubleSided_.get(), "StreamLOD::Terrain_RS_DoubleSided");
	}

	if (!blendStateOpaque_) {
		D3D11_BLEND_DESC bs{};
		bs.RenderTarget[0].BlendEnable = FALSE;
		bs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(device->CreateBlendState(&bs, blendStateOpaque_.put()))) return false;
		Util::SetResourceName(blendStateOpaque_.get(), "StreamLOD::Terrain_BS_Opaque");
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
		if (FAILED(device->CreateSamplerState(&sd, linearClampSampler_.put()))) return false;

		sd.Filter = D3D11_FILTER_ANISOTROPIC;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.MaxAnisotropy = 8u;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		if (FAILED(device->CreateSamplerState(&sd, anisoWrapSampler_.put()))) return false;
	}

	// Neutral earthy fallback diffuse (sRGB ~0.42, 0.40, 0.36) so unresolved mod LTEX never flashes white.
	if (!fallbackDiffuseSRV_) {
		fallbackDiffuseSRV_ = CreateSolid1x1SRV(device, 0xFF5C666Bu, "StreamLOD::TerrainFallbackDiffuse");
	}
	// Flat tangent-space normal (0.5, 0.5, 1.0) with low vanilla specular alpha (~0.10).
	if (!fallbackFlatNormalSRV_) {
		fallbackFlatNormalSRV_ = CreateSolid1x1SRV(device, 0x1AFF8080u, "StreamLOD::TerrainFallbackNormal");
	}
	// Matte TruePBR RMAOS (R=roughness 0.86, G=metallic 0.0, B=AO 1.0, A=0).
	if (!fallbackRmaosSRV_) {
		fallbackRmaosSRV_ = CreateSolid1x1SRV(device, 0x00FF00DCu, "StreamLOD::TerrainFallbackRmaos");
	}

	return terrainParamsCB_ && rvtBakeCB_ &&
	       dsStateStandardZ_ && dsStateReverseZ_ && dsStateDisabled_ &&
	       rsStateSolid_ && rsStateDoubleSided_ && blendStateOpaque_ &&
	       linearClampSampler_ && anisoWrapSampler_ &&
	       fallbackDiffuseSRV_ && fallbackFlatNormalSRV_ && fallbackRmaosSRV_;
}

bool GpuTerrainManager::BuildClipmapIndexBuffers(ID3D11Device* device)
{
	if (!device) {
		return false;
	}
	if (builtGridSize_ == config_.gridSize && fullGridMesh_.indexBuf && hollowRingMeshes_[0].indexBuf) {
		return true;
	}

	const std::uint32_t N = config_.gridSize;
	const std::uint32_t stride = N + 1u;
	const std::uint32_t quarterN = N / 4u;
	const std::uint32_t sectorQuads = std::max(1u, N / kClipmapSectorGrid);

	auto createIB = [&](const std::vector<std::uint32_t>& indices, const char* name, winrt::com_ptr<ID3D11Buffer>& outBuf) -> bool {
		D3D11_BUFFER_DESC ibd{};
		ibd.ByteWidth = static_cast<UINT>(indices.size() * sizeof(std::uint32_t));
		ibd.Usage = D3D11_USAGE_IMMUTABLE;
		ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		D3D11_SUBRESOURCE_DATA init{ indices.data(), 0u, 0u };
		if (FAILED(device->CreateBuffer(&ibd, &init, outBuf.put())) || !outBuf) {
			return false;
		}
		Util::SetResourceName(outBuf.get(), name);
		return true;
	};

	auto appendQuad = [&](std::vector<std::uint32_t>& out, std::uint32_t qx, std::uint32_t qy) {
		const std::uint32_t v00 = qy * stride + qx;
		const std::uint32_t v10 = v00 + 1u;
		const std::uint32_t v01 = v00 + stride;
		const std::uint32_t v11 = v01 + 1u;
		// CCW upward-facing (+Z) triangulation split along SW->NE diagonal, matching
		// CDLOD vertex morph collapse `(vx&1, vy&1)` onto `(0,0)-(2,0)-(2,2)` & `(0,0)-(2,2)-(0,2)`.
		out.push_back(v00);
		out.push_back(v10);
		out.push_back(v11);
		out.push_back(v00);
		out.push_back(v11);
		out.push_back(v01);
	};

	auto buildRingMesh = [&](bool hollow,
							 std::uint32_t holeMinX,
							 std::uint32_t holeMaxX,
							 std::uint32_t holeMinY,
							 std::uint32_t holeMaxY,
							 const char* name,
							 ClipmapRingMesh& outMesh) -> bool {
		std::vector<std::uint32_t> indices;
		indices.reserve(static_cast<std::size_t>(N) * N * (hollow ? 5u : 6u));
		outMesh.sectors.clear();
		outMesh.sectors.reserve(kClipmapSectorGrid * kClipmapSectorGrid);

		for (std::uint32_t sy = 0u; sy < kClipmapSectorGrid; ++sy) {
			const std::uint32_t qStartY = sy * sectorQuads;
			const std::uint32_t qEndY = (sy + 1u == kClipmapSectorGrid) ? N : (qStartY + sectorQuads);
			for (std::uint32_t sx = 0u; sx < kClipmapSectorGrid; ++sx) {
				const std::uint32_t qStartX = sx * sectorQuads;
				const std::uint32_t qEndX = (sx + 1u == kClipmapSectorGrid) ? N : (qStartX + sectorQuads);

				const std::uint32_t indexStart = static_cast<std::uint32_t>(indices.size());
				std::uint32_t minQx = N;
				std::uint32_t minQy = N;
				std::uint32_t maxQx = 0u;
				std::uint32_t maxQy = 0u;

				for (std::uint32_t qy = qStartY; qy < qEndY; ++qy) {
					for (std::uint32_t qx = qStartX; qx < qEndX; ++qx) {
						if (hollow && qx >= holeMinX && qx < holeMaxX && qy >= holeMinY && qy < holeMaxY) {
							continue;
						}
						appendQuad(indices, qx, qy);
						minQx = std::min(minQx, qx);
						minQy = std::min(minQy, qy);
						maxQx = std::max(maxQx, qx + 1u);
						maxQy = std::max(maxQy, qy + 1u);
					}
				}

				const std::uint32_t indexCount = static_cast<std::uint32_t>(indices.size()) - indexStart;
				if (indexCount > 0u) {
					ClipmapSector sec{};
					sec.indexStart = indexStart;
					sec.indexCount = indexCount;
					sec.minQuadX = static_cast<std::uint16_t>(minQx);
					sec.minQuadY = static_cast<std::uint16_t>(minQy);
					sec.maxQuadX = static_cast<std::uint16_t>(maxQx);
					sec.maxQuadY = static_cast<std::uint16_t>(maxQy);
					outMesh.sectors.push_back(sec);
				}
			}
		}

		outMesh.indexBuf = nullptr;
		if (!createIB(indices, name, outMesh.indexBuf)) {
			outMesh.sectors.clear();
			outMesh.totalIndexCount = 0u;
			return false;
		}
		outMesh.totalIndexCount = static_cast<std::uint32_t>(indices.size());
		return true;
	};

	// 1. Center ring (level 0): full N x N grid bucketed into 8x8 frustum-cullable sectors
	if (!buildRingMesh(false, 0u, 0u, 0u, 0u, "StreamLOD::TerrainFullGridIB", fullGridMesh_)) {
		return false;
	}

	// 2. Outer rings (levels 1..numLevels-1): 4 hollow rings for inner-ring parity offsets (dx, dy) in {0,1}x{0,1}.
	for (std::uint32_t dy = 0u; dy < 2u; ++dy) {
		for (std::uint32_t dx = 0u; dx < 2u; ++dx) {
			const std::uint32_t variant = dy * 2u + dx;
			const std::uint32_t holeMinX = quarterN + dx;
			const std::uint32_t holeMaxX = 3u * quarterN + dx;
			const std::uint32_t holeMinY = quarterN + dy;
			const std::uint32_t holeMaxY = 3u * quarterN + dy;

			if (!buildRingMesh(
					true,
					holeMinX,
					holeMaxX,
					holeMinY,
					holeMaxY,
					"StreamLOD::TerrainHollowRingIB",
					hollowRingMeshes_[variant])) {
				return false;
			}
		}
	}

	builtGridSize_ = N;
	return true;
}

void GpuTerrainManager::ReleaseRvtPool(RvtPool& pool)
{
	pool.slices.clear();
	pool.tiles.clear();
	pool.indirectionCPU.clear();
	pool.tileHasLandMask.clear();
	pool.indirectionSRV = nullptr;
	pool.indirectionTex = nullptr;
	pool.albedoSRV = nullptr;
	pool.albedoArray = nullptr;
	pool.normalRoughSRV = nullptr;
	pool.normalRoughArray = nullptr;
	pool.poolRes = 0u;
	pool.poolCount = 0u;
	pool.gridWidth = 0u;
	pool.gridHeight = 0u;
	pool.evictions = 0u;
}

bool GpuTerrainManager::AllocateSingleRvtPool(
	ID3D11Device* device,
	RvtPool& pool,
	std::uint32_t res,
	std::uint32_t count,
	std::uint32_t cellsPerTile,
	std::uint32_t gutterTexels,
	const char* debugPrefix)
{
	if (!device || res == 0u || count == 0u) {
		return false;
	}
	const std::uint32_t clampedGutter = std::clamp(gutterTexels, 0u, res / 8u);
	if (pool.poolRes == res &&
		pool.poolCount == count &&
		pool.cellsPerTile == cellsPerTile &&
		pool.gutterTexels == clampedGutter &&
		pool.albedoArray && pool.normalRoughArray) {
		return true;
	}

	pool.slices.clear();
	pool.albedoSRV = nullptr;
	pool.albedoArray = nullptr;
	pool.normalRoughSRV = nullptr;
	pool.normalRoughArray = nullptr;
	pool.poolRes = 0u;
	pool.poolCount = 0u;

	D3D11_TEXTURE2D_DESC td{};
	td.Width = res;
	td.Height = res;
	td.MipLevels = 0u; // Full hardware mip chain via GenerateMips
	td.ArraySize = count;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1u;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;

	const std::string albedoName = std::string(debugPrefix) + "AlbedoArray";
	const std::string normalName = std::string(debugPrefix) + "NormalRoughArray";

	if (FAILED(device->CreateTexture2D(&td, nullptr, pool.albedoArray.put())) || !pool.albedoArray) {
		logger::error("[StreamLOD] M2 Failed to allocate {} ({}x{} x {})", albedoName, res, res, count);
		return false;
	}
	Util::SetResourceName(pool.albedoArray.get(), albedoName.c_str());

	if (FAILED(device->CreateTexture2D(&td, nullptr, pool.normalRoughArray.put())) || !pool.normalRoughArray) {
		logger::error("[StreamLOD] M2 Failed to allocate {} ({}x{} x {})", normalName, res, res, count);
		pool.albedoArray = nullptr;
		return false;
	}
	Util::SetResourceName(pool.normalRoughArray.get(), normalName.c_str());

	D3D11_SHADER_RESOURCE_VIEW_DESC fullSrv{};
	fullSrv.Format = td.Format;
	fullSrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
	fullSrv.Texture2DArray.MostDetailedMip = 0u;
	fullSrv.Texture2DArray.MipLevels = static_cast<UINT>(-1);
	fullSrv.Texture2DArray.FirstArraySlice = 0u;
	fullSrv.Texture2DArray.ArraySize = count;

	if (FAILED(device->CreateShaderResourceView(pool.albedoArray.get(), &fullSrv, pool.albedoSRV.put())) ||
		FAILED(device->CreateShaderResourceView(pool.normalRoughArray.get(), &fullSrv, pool.normalRoughSRV.put()))) {
		pool.albedoArray = nullptr;
		pool.normalRoughArray = nullptr;
		return false;
	}

	pool.slices.resize(count);
	for (std::uint32_t s = 0u; s < count; ++s) {
		D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
		rtvd.Format = td.Format;
		rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
		rtvd.Texture2DArray.MipSlice = 0u;
		rtvd.Texture2DArray.FirstArraySlice = s;
		rtvd.Texture2DArray.ArraySize = 1u;

		D3D11_SHADER_RESOURCE_VIEW_DESC sliceSrv{};
		sliceSrv.Format = td.Format;
		sliceSrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
		sliceSrv.Texture2DArray.MostDetailedMip = 0u;
		sliceSrv.Texture2DArray.MipLevels = static_cast<UINT>(-1);
		sliceSrv.Texture2DArray.FirstArraySlice = s;
		sliceSrv.Texture2DArray.ArraySize = 1u;

		if (FAILED(device->CreateRenderTargetView(pool.albedoArray.get(), &rtvd, pool.slices[s].albedoRTV.put())) ||
			FAILED(device->CreateRenderTargetView(pool.normalRoughArray.get(), &rtvd, pool.slices[s].normalRoughRTV.put())) ||
			FAILED(device->CreateShaderResourceView(pool.albedoArray.get(), &sliceSrv, pool.slices[s].albedoSliceSRV.put())) ||
			FAILED(device->CreateShaderResourceView(pool.normalRoughArray.get(), &sliceSrv, pool.slices[s].normalRoughSliceSRV.put()))) {
			pool.slices.clear();
			pool.albedoSRV = nullptr;
			pool.albedoArray = nullptr;
			pool.normalRoughSRV = nullptr;
			pool.normalRoughArray = nullptr;
			return false;
		}
	}

	pool.cellsPerTile = cellsPerTile;
	pool.gutterTexels = clampedGutter;
	pool.poolRes = res;
	pool.poolCount = count;
	return true;
}

bool GpuTerrainManager::AllocateRvtPagePools(ID3D11Device* device)
{
	if (!device) {
		return false;
	}
	if (!AllocateSingleRvtPool(
			device,
			farRvt_,
			config_.rvtPageResolution,
			config_.rvtPageCount,
			config_.cellsPerRvtTile,
			config_.rvtGutterTexels,
			"StreamLOD::TerrainRvt")) {
		return false;
	}

	if (config_.enableNearRvt) {
		if (!AllocateSingleRvtPool(
				device,
				nearRvt_,
				config_.nearRvtPageResolution,
				config_.nearRvtPageCount,
				1u,
				config_.rvtGutterTexels,
				"StreamLOD::TerrainNearRvt")) {
			logger::warn(
				"[StreamLOD] M2 Near RVT pool allocation ({}x{} x {}) failed; continuing with Far RVT only",
				config_.nearRvtPageResolution,
				config_.nearRvtPageResolution,
				config_.nearRvtPageCount);
			ReleaseRvtPool(nearRvt_);
		}
	} else {
		ReleaseRvtPool(nearRvt_);
	}
	return true;
}

void GpuTerrainManager::ClearClipmapPixelShaders()
{
	auto releasePtr = [](auto*& p) {
		if (p) {
			p->Release();
			p = nullptr;
		}
	};
	releasePtr(clipmapPSDeferred_);
	releasePtr(clipmapPSForward_);
	releasePtr(clipmapPSDepth_);
}

void GpuTerrainManager::ClearShaderCache()
{
	auto releasePtr = [](auto*& p) {
		if (p) {
			p->Release();
			p = nullptr;
		}
	};
	releasePtr(clipmapVS_);
	ClearClipmapPixelShaders();
	releasePtr(rvtBakeVS_);
	releasePtr(rvtBakePS_);
}

void GpuTerrainManager::StopWorkers()
{
	if (atlasWorker_.joinable()) {
		atlasWorker_.request_stop();
		atlasWorker_.join();
	}
	if (texWorker_.joinable()) {
		texWorker_.request_stop();
		texQueueCv_.notify_all();
		texWorker_.join();
	}
}

void GpuTerrainManager::PauseForCacheClear()
{
	generation_.fetch_add(1u, std::memory_order_acq_rel);
	StopWorkers();
	atlasBuilding_.store(false, std::memory_order_release);
	{
		std::scoped_lock lk(readyAtlasMutex_);
		readyAtlas_.reset();
	}
	{
		std::scoped_lock lk(texQueueMutex_);
		materialReadQueue_.clear();
		materialUploadQueue_.clear();
	}
}

void GpuTerrainManager::Release()
{
	StopWorkers();
	ClearShaderCache();

	{
		std::scoped_lock lk(readyAtlasMutex_);
		readyAtlas_.reset();
	}
	{
		std::scoped_lock lk(texQueueMutex_);
		materialReadQueue_.clear();
		materialUploadQueue_.clear();
	}
	{
		std::scoped_lock lk(texSeenMutex_);
		knownTextures_.clear();
	}

	atlasReady_.store(false, std::memory_order_release);
	atlasBuilding_.store(false, std::memory_order_release);
	activeWorldspaceId_ = kInvalidFormId;

	materials_.clear();
	textureCache_.clear();
	ReleaseRvtPool(farRvt_);
	ReleaseRvtPool(nearRvt_);
	ReleaseMacroAtlas();
	boundsMinZ_.clear();
	boundsMaxZ_.clear();
	boundsGridW_ = 0u;
	boundsGridH_ = 0u;
	materialPrefetchCursor_ = 0u;
	hasStochasticTilingState_ = false;
	atlasMeta_ = {};

	srvHeightmap_ = nullptr;
	texHeightmap_ = nullptr;
	heightmapMaxMip_ = 0.0f;
	srvWorldNormal_ = nullptr;
	texWorldNormal_ = nullptr;
	srvVertexColor_ = nullptr;
	texVertexColor_ = nullptr;
	srvSplatWeights_ = nullptr;
	texSplatWeights_ = nullptr;
	srvQuadPalettes_ = nullptr;
	texQuadPalettes_ = nullptr;
	texTerrainShadowsHeight_ = nullptr;
	landCellMask_.clear();

	fullGridMesh_.indexBuf = nullptr;
	fullGridMesh_.sectors.clear();
	fullGridMesh_.totalIndexCount = 0u;
	for (auto& hm : hollowRingMeshes_) {
		hm.indexBuf = nullptr;
		hm.sectors.clear();
		hm.totalIndexCount = 0u;
	}
	builtGridSize_ = 0u;

	fallbackDiffuseSRV_ = nullptr;
	fallbackFlatNormalSRV_ = nullptr;
	fallbackRmaosSRV_ = nullptr;
	terrainParamsCB_.reset();
	rvtBakeCB_.reset();

	dsStateStandardZ_ = nullptr;
	dsStateReverseZ_ = nullptr;
	dsStateDisabled_ = nullptr;
	rsStateSolid_ = nullptr;
	rsStateDoubleSided_ = nullptr;
	blendStateOpaque_ = nullptr;
	linearClampSampler_ = nullptr;
	anisoWrapSampler_ = nullptr;

	initialized_ = false;
}

ID3D11VertexShader* GpuTerrainManager::GetClipmapVS()
{
	if (!clipmapVS_) {
		clipmapVS_ = static_cast<ID3D11VertexShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\TerrainClipmap.hlsl", {}, "vs_5_0"));
		if (!clipmapVS_) {
			logger::error("[StreamLOD] M2 Failed to compile TerrainClipmap.hlsl VS");
		}
	}
	return clipmapVS_;
}

ID3D11PixelShader* GpuTerrainManager::GetClipmapPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearClipmapPixelShaders();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? clipmapPSDeferred_ : clipmapPSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		streamlod::host::AppendHostShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\TerrainClipmap.hlsl", defines, "ps_5_0"));
		if (!slot) {
			logger::error("[StreamLOD] M2 Failed to compile TerrainClipmap.hlsl PS (deferred={}, reverseZ={})", deferredPass, reverseZ);
		}
	}
	return slot;
}

ID3D11PixelShader* GpuTerrainManager::GetClipmapDepthPS(bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearClipmapPixelShaders();
		cachedPSReverseZ_ = reverseZ;
	}
	if (!clipmapPSDepth_) {
		std::vector<std::pair<const char*, const char*>> defines;
		defines.push_back({ "DEPTH_ONLY", "1" });
		if (reverseZ) {
			defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
		}
		clipmapPSDepth_ = static_cast<ID3D11PixelShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\TerrainClipmap.hlsl", defines, "ps_5_0"));
		if (!clipmapPSDepth_) {
			logger::error("[StreamLOD] M2 Failed to compile TerrainClipmap.hlsl DEPTH_ONLY PS");
		}
	}
	return clipmapPSDepth_;
}

ID3D11VertexShader* GpuTerrainManager::GetRvtBakeVS()
{
	if (!rvtBakeVS_) {
		rvtBakeVS_ = static_cast<ID3D11VertexShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\TerrainRvtBake.hlsl", {}, "vs_5_0"));
		if (!rvtBakeVS_) {
			logger::error("[StreamLOD] M2 Failed to compile TerrainRvtBake.hlsl VS");
		}
	}
	return rvtBakeVS_;
}

ID3D11PixelShader* GpuTerrainManager::GetRvtBakePS()
{
	if (!rvtBakePS_) {
		rvtBakePS_ = static_cast<ID3D11PixelShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\TerrainRvtBake.hlsl", {}, "ps_5_0"));
		if (!rvtBakePS_) {
			logger::error("[StreamLOD] M2 Failed to compile TerrainRvtBake.hlsl PS");
		}
	}
	return rvtBakePS_;
}

bool GpuTerrainManager::BeginWorldspace(
	ID3D11Device* device,
	std::shared_ptr<const WorldIndex> worldIndex,
	WorldspaceId worldspaceId,
	std::shared_ptr<const VirtualFileSystem> vfs,
	std::shared_ptr<const TruePbrCatalog> pbrCatalog,
	const TerrainConfig& config,
	bool allowParentCompositing,
	std::shared_ptr<const SeasonSwapCatalog> seasonCatalog,
	Season activeSeason,
	std::string_view seasonWorldspaceEdid)
{
	if (!device || !worldIndex || worldspaceId == kInvalidFormId) {
		return false;
	}

	StopWorkers();
	config_ = SanitizeConfig(config);
	diskCache_ = std::make_unique<DiskCache>(config_.ddcRoot, WorldTerrainAtlas::kFormatVersion);

	if (!initialized_) {
		SetupResources(config_);
		if (!initialized_) {
			return false;
		}
	} else {
		if (!BuildClipmapIndexBuffers(device) || !AllocateRvtPagePools(device)) {
			return false;
		}
	}

	const std::uint64_t newGen = generation_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	activeWorldspaceId_ = worldspaceId;
	atlasReady_.store(false, std::memory_order_release);
	atlasBuilding_.store(false, std::memory_order_release);
	vfs_ = std::move(vfs);

	{
		std::scoped_lock lk(readyAtlasMutex_);
		readyAtlas_.reset();
	}
	{
		std::scoped_lock lk(texQueueMutex_);
		materialReadQueue_.clear();
		materialUploadQueue_.clear();
	}

	const WorldspaceSection* ws = worldIndex->FindWorldspace(worldspaceId);
	const bool willCompositeParent = allowParentCompositing && worldIndex->NeedsParentCompositing(worldspaceId);
	if (!ws || (ws->landCells.empty() && !willCompositeParent)) {
		logger::info("[StreamLOD] M2 Worldspace 0x{:08X} has no LAND cells; GPU terrain idle", worldspaceId);
		return false;
	}

	TerrainBuildOptions buildOpts{};
	buildOpts.samplesPerCell = config_.atlasSamplesPerCell;

	const std::filesystem::path ddcRoot = config_.ddcRoot;
	std::string wsEdid = !seasonWorldspaceEdid.empty() ? std::string(seasonWorldspaceEdid) : ws->editorId;
	if (seasonWorldspaceEdid.empty() && willCompositeParent) {
		Vec3 parentOff{};
		if (const WorldspaceSection* parentWs = worldIndex->ResolveParentWorldspace(worldspaceId, parentOff)) {
			if (!parentWs->editorId.empty()) {
				wsEdid = parentWs->editorId;
			}
		}
	}
	atlasBuilding_.store(true, std::memory_order_release);

	// Launch texture streamer worker & async WorldTerrainAtlas DDC/build worker.
	texWorker_ = std::jthread([this](std::stop_token st) { TexWorkerLoop(st); });
	atlasWorker_ = std::jthread([this, newGen, worldIndex, worldspaceId, wsEdid, pbrCatalog, buildOpts, ddcRoot, willCompositeParent, seasonCatalog, activeSeason](std::stop_token st) {
		const auto t0 = std::chrono::steady_clock::now();
		DiskCache localCache(ddcRoot, WorldTerrainAtlas::kFormatVersion);
		ContentHash key = TerrainBuilder::ComputeAtlasCacheKey(worldIndex->loadOrderFingerprint, worldspaceId, buildOpts);
		if (willCompositeParent) {
			ContentHasher kh;
			kh.Update(key.bytes);
			kh.Update(std::string_view("m6_parent_composite_v1"));
			key = kh.Finalize();
		}

		std::optional<WorldTerrainAtlas> atlasOpt;
		bool fromCache = false;
		if (!st.stop_requested()) {
			if (auto cached = TerrainBuilder::LoadAtlasFromDiskCache(localCache, key)) {
				if (cached->IsValid()) {
					atlasOpt = std::move(*cached);
					fromCache = true;
				}
			}
		}

		if (!atlasOpt && !st.stop_requested()) {
			if (!willCompositeParent && worldIndex->NeedsParentCompositing(worldspaceId)) {
				if (const auto* rawWs = worldIndex->FindWorldspace(worldspaceId)) {
					WorldIndex tempSingle;
					tempSingle.textureSets = worldIndex->textureSets;
					tempSingle.landTextures = worldIndex->landTextures;
					WorldspaceSection copy = *rawWs;
					copy.parentWorldspaceId = kInvalidFormId;
					copy.parentUseFlags = 0u;
					tempSingle.worldspaces.push_back(std::move(copy));
					atlasOpt = TerrainBuilder::BuildWorldTerrain(tempSingle, worldspaceId, pbrCatalog.get(), buildOpts);
				}
			} else {
				atlasOpt = TerrainBuilder::BuildWorldTerrain(*worldIndex, worldspaceId, pbrCatalog.get(), buildOpts);
			}
			if (atlasOpt && atlasOpt->IsValid() && !st.stop_requested()) {
				if (!TerrainBuilder::SaveAtlasToDiskCache(localCache, key, *atlasOpt)) {
					if (!warnedDdcWriteFail_.exchange(true, std::memory_order_relaxed)) {
						logger::warn("[StreamLOD] M2 Failed to write terrain atlas DDC to '{}'", PathToUtf8(ddcRoot));
					}
				}
			}
		}

		// M6 Seasons of Skyrim: apply runtime LTEX seasonal material texture swaps in-memory
		// without needing separate seasonal .trn disk caches!
		if (atlasOpt && atlasOpt->IsValid() && !st.stop_requested() &&
			seasonCatalog && activeSeason != Season::Default && seasonCatalog->RuleCount() > 0u) {
			std::unordered_map<std::string, FormId> ltexByEdid;
			ltexByEdid.reserve(worldIndex->landTextures.size());
			for (const auto& [fid, lt] : worldIndex->landTextures) {
				if (!lt.editorId.empty()) {
					std::string lo = lt.editorId;
					std::transform(lo.begin(), lo.end(), lo.begin(),
						[](unsigned char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c); });
					ltexByEdid.emplace(std::move(lo), fid);
				}
			}

			std::uint32_t swappedMats = 0u;
			auto endsWithRmaos = [](std::string_view p) noexcept {
				constexpr std::string_view kSuffix = "_rmaos.dds";
				if (p.size() < kSuffix.size()) return false;
				for (std::size_t i = 0u; i < kSuffix.size(); ++i) {
					const char a = p[p.size() - kSuffix.size() + i];
					const char al = (a >= 'A' && a <= 'Z') ? static_cast<char>(a - 'A' + 'a') : a;
					if (al != kSuffix[i]) return false;
				}
				return true;
			};
			auto startsWithPbr = [](std::string_view p) {
				const std::string norm = NormalizeVfsPath(p);
				return norm.starts_with("textures\\pbr\\");
			};
			for (TerrainLayerMaterial& mat : atlasOpt->materials) {
				auto itLt = worldIndex->landTextures.find(mat.landTextureFormId);
				const std::string_view origEdid = (itLt != worldIndex->landTextures.end()) ? std::string_view(itLt->second.editorId) : std::string_view{};
				const auto swap = seasonCatalog->ResolveFormSwap(
					activeSeason, mat.landTextureFormId, origEdid, wsEdid, SeasonFormCategory::LandTexture);
				if (!swap || swap->remove) {
					continue;
				}
				FormId targetLtexId = swap->targetFormId;
				if (targetLtexId == kInvalidFormId && !swap->targetEditorId.empty()) {
					std::string lo = swap->targetEditorId;
					std::transform(lo.begin(), lo.end(), lo.begin(),
						[](unsigned char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c); });
					if (auto it = ltexByEdid.find(lo); it != ltexByEdid.end()) {
						targetLtexId = it->second;
					}
				}
				if (targetLtexId == kInvalidFormId || targetLtexId == mat.landTextureFormId) {
					continue;
				}
				const auto itTarget = worldIndex->landTextures.find(targetLtexId);
				if (itTarget == worldIndex->landTextures.end()) {
					continue;
				}
				const auto itTxst = worldIndex->textureSets.find(itTarget->second.textureSetFormId);
				if (itTxst == worldIndex->textureSets.end() || itTxst->second.diffusePath.empty()) {
					continue;
				}
				mat.landTextureFormId = targetLtexId;
				mat.diffusePath = itTxst->second.diffusePath;
				mat.normalPath = itTxst->second.normalPath;
				mat.rmaosPath.clear();
				mat.isTruePbr = false;
				mat.roughnessScale = 1.0f;
				mat.roughnessOffset = 0.0f;
				if (!itTxst->second.rmaosOrSpecPath.empty() && endsWithRmaos(itTxst->second.rmaosOrSpecPath)) {
					mat.rmaosPath = itTxst->second.rmaosOrSpecPath;
					mat.isTruePbr = true;
				}
				if (pbrCatalog) {
					if (const TruePbrRule* rule = pbrCatalog->Match(mat.diffusePath)) {
						mat.isTruePbr = true;
						if (!rule->diffusePath.empty() && !startsWithPbr(mat.diffusePath)) {
							mat.diffusePath = rule->diffusePath;
						}
						if (!rule->normalPath.empty()) mat.normalPath = rule->normalPath;
						if (!rule->rmaosPath.empty()) mat.rmaosPath = rule->rmaosPath;
						mat.roughnessScale = rule->roughnessScale;
						mat.roughnessOffset = rule->roughnessOffset;
					}
				}
				++swappedMats;
			}
			if (swappedMats > 0u) {
				logger::info(
					"[StreamLOD] M6 Seasons ({}): swapped {} terrain LTEX materials for 0x{:08X}",
					SeasonDisplayName(activeSeason),
					swappedMats,
					worldspaceId);
			}
		}

		const auto t1 = std::chrono::steady_clock::now();
		const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

		if (atlasOpt && atlasOpt->IsValid() &&
			!st.stop_requested() &&
			newGen == generation_.load(std::memory_order_acquire)) {
			logger::info(
				"[StreamLOD] M2 Terrain atlas ready for 0x{:08X} ({}, {:.1f} ms): {}x{} ({}x{} cells), {} materials, height [{:.0f}, {:.0f}], water {:.0f}",
				worldspaceId,
				fromCache ? "DDC hit" : "fresh stitch",
				ms,
				atlasOpt->width,
				atlasOpt->height,
				atlasOpt->CellsX(),
				atlasOpt->CellsY(),
				atlasOpt->materials.size(),
				atlasOpt->minHeight,
				atlasOpt->maxHeight,
				atlasOpt->defaultWaterHeight);

			std::scoped_lock lk(readyAtlasMutex_);
			readyAtlas_ = ReadyAtlasPayload{ newGen, std::move(*atlasOpt), fromCache };
		} else if (!st.stop_requested()) {
			logger::warn("[StreamLOD] M2 Failed to build valid WorldTerrainAtlas for 0x{:08X}", worldspaceId);
		}
		atlasBuilding_.store(false, std::memory_order_release);
	});

	return true;
}

bool GpuTerrainManager::BeginWorldspaceFromAtlas(
	ID3D11Device* device,
	WorldTerrainAtlas atlas,
	std::shared_ptr<const VirtualFileSystem> vfs,
	const TerrainConfig& config)
{
	if (!device || !atlas.IsValid()) {
		return false;
	}

	StopWorkers();
	config_ = SanitizeConfig(config);
	if (!initialized_) {
		SetupResources(config_);
		if (!initialized_) {
			return false;
		}
	} else {
		if (!BuildClipmapIndexBuffers(device) || !AllocateRvtPagePools(device)) {
			return false;
		}
	}

	const std::uint64_t newGen = generation_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
	activeWorldspaceId_ = atlas.worldspaceId;
	atlasReady_.store(false, std::memory_order_release);
	atlasBuilding_.store(false, std::memory_order_release);
	vfs_ = std::move(vfs);

	{
		std::scoped_lock lk(texQueueMutex_);
		materialReadQueue_.clear();
		materialUploadQueue_.clear();
	}
	{
		std::scoped_lock lk(readyAtlasMutex_);
		readyAtlas_ = ReadyAtlasPayload{ newGen, std::move(atlas), false };
	}

	texWorker_ = std::jthread([this](std::stop_token st) { TexWorkerLoop(st); });
	return true;
}

bool GpuTerrainManager::UploadWorldspaceAtlas(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	WorldTerrainAtlas&& atlas,
	bool fromCache)
{
	if (!device || !ctx || !atlas.IsValid()) {
		return false;
	}

	auto uploadTex2D = [&](std::uint32_t w,
						   std::uint32_t h,
						   DXGI_FORMAT fmt,
						   const void* data,
						   std::uint32_t rowPitch,
						   const char* name,
						   winrt::com_ptr<ID3D11Texture2D>& outTex,
						   winrt::com_ptr<ID3D11ShaderResourceView>& outSrv) -> bool {
		outSrv = nullptr;
		outTex = nullptr;
		D3D11_TEXTURE2D_DESC td{};
		td.Width = w;
		td.Height = h;
		td.MipLevels = 1u;
		td.ArraySize = 1u;
		td.Format = fmt;
		td.SampleDesc.Count = 1u;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA init{ data, rowPitch, rowPitch * h };
		if (FAILED(device->CreateTexture2D(&td, &init, outTex.put())) || !outTex) {
			return false;
		}
		Util::SetResourceName(outTex.get(), name);
		if (FAILED(device->CreateShaderResourceView(outTex.get(), nullptr, outSrv.put())) || !outSrv) {
			outTex = nullptr;
			return false;
		}
		return true;
	};

	// Build a land-aware CPU heightmap mip pyramid (levels 0..4) so coarse distant clipmap rings
	// sample anti-aliased ridge heights without ocean voids pulling coastal cliffs underwater!
	auto uploadHeightmapPyramid = [&]() -> bool {
		srvHeightmap_ = nullptr;
		texHeightmap_ = nullptr;
		heightmapMaxMip_ = 0.0f;

		std::vector<std::uint32_t> mipW{ atlas.width };
		std::vector<std::uint32_t> mipH{ atlas.height };
		std::vector<std::vector<std::uint16_t>> mipHeights(1u);
		std::vector<std::vector<std::uint8_t>> mipValid(1u);

		mipHeights[0] = atlas.heightU16;
		const std::size_t baseCount = static_cast<std::size_t>(atlas.width) * atlas.height;
		mipValid[0].resize(baseCount, 0u);
		for (std::size_t i = 0; i < baseCount; ++i) {
			mipValid[0][i] = (atlas.vertexColorRgba8[i * 4u + 3u] > 16u) ? 1u : 0u;
		}

		while (mipW.size() < kMaxHeightmapMips && mipW.back() >= 8u && mipH.back() >= 8u) {
			const std::uint32_t sw = mipW.back();
			const std::uint32_t sh = mipH.back();
			const std::uint32_t dw = std::max(1u, sw >> 1u);
			const std::uint32_t dh = std::max(1u, sh >> 1u);
			const auto& srcH = mipHeights.back();
			const auto& srcV = mipValid.back();

			std::vector<std::uint16_t> dstH(static_cast<std::size_t>(dw) * dh, 0u);
			std::vector<std::uint8_t> dstV(static_cast<std::size_t>(dw) * dh, 0u);
			const bool oddW = (sw & 1u) != 0u;
			const bool oddH = (sh & 1u) != 0u;

			for (std::uint32_t dy = 0u; dy < dh; ++dy) {
				const std::uint32_t sy0 = dy * 2u;
				const std::uint32_t sy1 = std::min(sh - 1u, (dy + 1u == dh && oddH) ? (sy0 + 2u) : (sy0 + 1u));
				const std::size_t dstRow = static_cast<std::size_t>(dy) * dw;

				for (std::uint32_t dx = 0u; dx < dw; ++dx) {
					const std::uint32_t sx0 = dx * 2u;
					const std::uint32_t sx1 = std::min(sw - 1u, (dx + 1u == dw && oddW) ? (sx0 + 2u) : (sx0 + 1u));

					std::uint64_t landSum = 0u;
					std::uint32_t landCnt = 0u;
					std::uint64_t allSum = 0u;
					std::uint32_t allCnt = 0u;

					for (std::uint32_t sy = sy0; sy <= sy1; ++sy) {
						const std::size_t sRow = static_cast<std::size_t>(sy) * sw;
						for (std::uint32_t sx = sx0; sx <= sx1; ++sx) {
							const std::size_t si = sRow + sx;
							const std::uint16_t hv = srcH[si];
							allSum += hv;
							++allCnt;
							if (srcV[si] != 0u) {
								landSum += hv;
								++landCnt;
							}
						}
					}

					const std::size_t di = dstRow + dx;
					if (landCnt > 0u) {
						dstH[di] = static_cast<std::uint16_t>((landSum + (landCnt / 2u)) / landCnt);
						dstV[di] = 1u;
					} else {
						dstH[di] = (allCnt > 0u) ? static_cast<std::uint16_t>((allSum + (allCnt / 2u)) / allCnt) : 0u;
						dstV[di] = 0u;
					}
				}
			}

			mipW.push_back(dw);
			mipH.push_back(dh);
			mipHeights.push_back(std::move(dstH));
			mipValid.push_back(std::move(dstV));
		}

		const std::uint32_t mipCount = static_cast<std::uint32_t>(mipHeights.size());
		std::vector<D3D11_SUBRESOURCE_DATA> subres(mipCount);
		for (std::uint32_t m = 0u; m < mipCount; ++m) {
			subres[m].pSysMem = mipHeights[m].data();
			subres[m].SysMemPitch = mipW[m] * static_cast<UINT>(sizeof(std::uint16_t));
			subres[m].SysMemSlicePitch = subres[m].SysMemPitch * mipH[m];
		}

		D3D11_TEXTURE2D_DESC td{};
		td.Width = atlas.width;
		td.Height = atlas.height;
		td.MipLevels = mipCount;
		td.ArraySize = 1u;
		td.Format = DXGI_FORMAT_R16_UNORM;
		td.SampleDesc.Count = 1u;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(device->CreateTexture2D(&td, subres.data(), texHeightmap_.put())) || !texHeightmap_) {
			return false;
		}
		Util::SetResourceName(texHeightmap_.get(), "StreamLOD::TerrainHeightmap");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
		srvd.Format = DXGI_FORMAT_R16_UNORM;
		srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvd.Texture2D.MostDetailedMip = 0u;
		srvd.Texture2D.MipLevels = mipCount;
		if (FAILED(device->CreateShaderResourceView(texHeightmap_.get(), &srvd, srvHeightmap_.put())) || !srvHeightmap_) {
			texHeightmap_ = nullptr;
			return false;
		}
		heightmapMaxMip_ = static_cast<float>(mipCount - 1u);
		return true;
	};

	if (!uploadHeightmapPyramid() ||
		!uploadTex2D(atlas.width, atlas.height, DXGI_FORMAT_R8G8_UNORM, atlas.normalRg8.data(), atlas.width * 2u,
			"StreamLOD::TerrainWorldNormal", texWorldNormal_, srvWorldNormal_) ||
		!uploadTex2D(atlas.width, atlas.height, DXGI_FORMAT_R8G8B8A8_UNORM, atlas.vertexColorRgba8.data(), atlas.width * 4u,
			"StreamLOD::TerrainVertexColor", texVertexColor_, srvVertexColor_) ||
		!uploadTex2D(atlas.splatWidth, atlas.splatHeight, DXGI_FORMAT_R8G8B8A8_UNORM, atlas.splatWeightsRgba8.data(), atlas.splatWidth * 4u,
			"StreamLOD::TerrainSplatWeights", texSplatWeights_, srvSplatWeights_)) {
		logger::error("[StreamLOD] M2 Failed to upload worldspace terrain atlas GPU textures");
		return false;
	}

	// M7: Upload quad palette table (DXGI_FORMAT_R16G16B16A16_UINT) for GPU distant grass LTEX lookup.
	texQuadPalettes_ = nullptr;
	srvQuadPalettes_ = nullptr;
	if (atlas.quadsX > 0u && atlas.quadsY > 0u &&
		atlas.quadPalettes.size() == static_cast<std::size_t>(atlas.quadsX) * atlas.quadsY) {
		(void)uploadTex2D(
			atlas.quadsX,
			atlas.quadsY,
			DXGI_FORMAT_R16G16B16A16_UINT,
			atlas.quadPalettes.data(),
			atlas.quadsX * static_cast<std::uint32_t>(sizeof(TerrainQuadPalette)),
			"StreamLOD::TerrainQuadPalettes",
			texQuadPalettes_,
			srvQuadPalettes_);
	}

	// M6: Build compact per-cell LAND validity mask (1 byte/cell) for O(1) coverage-aware
	// vanilla .btr/.bto/.btt suppression (preserves borderlands on partial-LAND worlds like BSHeartland!).
	{
		const std::uint32_t cxCount = atlas.CellsX();
		const std::uint32_t cyCount = atlas.CellsY();
		landCellMask_.assign(static_cast<std::size_t>(cxCount) * cyCount, 0u);
		for (std::uint32_t ly = 0u; ly < cyCount; ++ly) {
			const std::int32_t cellY = atlas.minCell.y + static_cast<std::int32_t>(ly);
			for (std::uint32_t lx = 0u; lx < cxCount; ++lx) {
				const std::int32_t cellX = atlas.minCell.x + static_cast<std::int32_t>(lx);
				if (atlas.HasLandAtCell(cellX, cellY)) {
					landCellMask_[static_cast<std::size_t>(ly) * cxCount + lx] = 1u;
				}
			}
		}
	}

	// M6: Build compact North-at-top R16_UNORM heightmap (<= 2048px max dim) for live TerrainShadows feed.
	texTerrainShadowsHeight_ = nullptr;
	if (atlas.width >= 2u && atlas.height >= 2u && !atlas.heightU16.empty()) {
		constexpr std::uint32_t kMaxShadowDim = 2048u;
		const std::uint32_t maxDim = std::max(atlas.width, atlas.height);
		const std::uint32_t dsW = (maxDim > kMaxShadowDim)
			? std::max(2u, static_cast<std::uint32_t>((static_cast<std::uint64_t>(atlas.width) * kMaxShadowDim) / maxDim))
			: atlas.width;
		const std::uint32_t dsH = (maxDim > kMaxShadowDim)
			? std::max(2u, static_cast<std::uint32_t>((static_cast<std::uint64_t>(atlas.height) * kMaxShadowDim) / maxDim))
			: atlas.height;

		std::vector<std::uint16_t> northTopH(static_cast<std::size_t>(dsW) * dsH, 0u);
		const double scaleX = static_cast<double>(atlas.width - 1u) / static_cast<double>(dsW - 1u);
		const double scaleY = static_cast<double>(atlas.height - 1u) / static_cast<double>(dsH - 1u);
		for (std::uint32_t y = 0u; y < dsH; ++y) {
			// Flip Y: row 0 = North (srcY = atlas.height - 1), row dsH-1 = South (srcY = 0)
			const double srcYf = static_cast<double>(atlas.height - 1u) - static_cast<double>(y) * scaleY;
			const std::uint32_t sy0 = static_cast<std::uint32_t>(std::clamp(std::floor(srcYf), 0.0, static_cast<double>(atlas.height - 1u)));
			const std::uint32_t sy1 = std::min(atlas.height - 1u, sy0 + 1u);
			const double fy = std::clamp(srcYf - static_cast<double>(sy0), 0.0, 1.0);
			const std::size_t row0 = static_cast<std::size_t>(sy0) * atlas.width;
			const std::size_t row1 = static_cast<std::size_t>(sy1) * atlas.width;
			const std::size_t dstRow = static_cast<std::size_t>(y) * dsW;

			for (std::uint32_t x = 0u; x < dsW; ++x) {
				const double srcXf = static_cast<double>(x) * scaleX;
				const std::uint32_t sx0 = static_cast<std::uint32_t>(std::clamp(std::floor(srcXf), 0.0, static_cast<double>(atlas.width - 1u)));
				const std::uint32_t sx1 = std::min(atlas.width - 1u, sx0 + 1u);
				const double fx = std::clamp(srcXf - static_cast<double>(sx0), 0.0, 1.0);

				const double h00 = static_cast<double>(atlas.heightU16[row0 + sx0]);
				const double h10 = static_cast<double>(atlas.heightU16[row0 + sx1]);
				const double h01 = static_cast<double>(atlas.heightU16[row1 + sx0]);
				const double h11 = static_cast<double>(atlas.heightU16[row1 + sx1]);
				const double h0 = h00 + (h10 - h00) * fx;
				const double h1 = h01 + (h11 - h01) * fx;
				const double hv = h0 + (h1 - h0) * fy;
				northTopH[dstRow + x] = static_cast<std::uint16_t>(std::clamp(std::lround(hv), 0l, 65535l));
			}
		}

		D3D11_TEXTURE2D_DESC td{};
		td.Width = dsW;
		td.Height = dsH;
		td.MipLevels = 1u;
		td.ArraySize = 1u;
		td.Format = DXGI_FORMAT_R16_UNORM;
		td.SampleDesc.Count = 1u;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		D3D11_SUBRESOURCE_DATA initData{ northTopH.data(), dsW * static_cast<UINT>(sizeof(std::uint16_t)), 0u };
		if (SUCCEEDED(device->CreateTexture2D(&td, &initData, texTerrainShadowsHeight_.put())) && texTerrainShadowsHeight_) {
			Util::SetResourceName(texTerrainShadowsHeight_.get(), "StreamLOD::TerrainShadowsHeightmap");
		}
	}

	BuildTileHeightBounds(atlas);

	if (!InitRvtPoolForAtlas(device, ctx, farRvt_, atlas, "StreamLOD::TerrainRvtIndirection")) {
		return false;
	}

	if (config_.enableNearRvt && nearRvt_.IsPoolAllocated()) {
		if (!InitRvtPoolForAtlas(device, ctx, nearRvt_, atlas, "StreamLOD::TerrainNearRvtIndirection")) {
			logger::warn("[StreamLOD] M2 Failed to initialize Near RVT indirection; continuing with Far RVT only");
			ReleaseRvtPool(nearRvt_);
		}
	} else {
		nearRvt_.tiles.clear();
		nearRvt_.indirectionCPU.clear();
		nearRvt_.tileHasLandMask.clear();
		nearRvt_.indirectionSRV = nullptr;
		nearRvt_.indirectionTex = nullptr;
		nearRvt_.gridWidth = 0u;
		nearRvt_.gridHeight = 0u;
	}

	if (!InitMacroAtlasForAtlas(device, ctx, atlas)) {
		logger::warn("[StreamLOD] M2 Global Macro Atlas disabled or unavailable; continuing with Tier 0/1 RVT");
	}

	// Populate material slots (reusing any LTEX DDS textures already warm in textureCache_!).
	materials_.clear();
	materials_.resize(atlas.materials.size());
	materialPrefetchCursor_ = 0u;
	for (std::size_t i = 0; i < atlas.materials.size(); ++i) {
		ResidentMaterial& rm = materials_[i];
		rm.info = atlas.materials[i];

		bool allCached = true;
		auto tryWarm = [&](const std::string& path, winrt::com_ptr<ID3D11ShaderResourceView>& outSrv) {
			if (path.empty()) {
				return;
			}
			if (auto it = textureCache_.find(path); it != textureCache_.end()) {
				outSrv = it->second;
			} else {
				allCached = false;
			}
		};
		tryWarm(rm.info.diffusePath, rm.diffuseSRV);
		tryWarm(rm.info.normalPath, rm.normalSRV);
		tryWarm(rm.info.rmaosPath, rm.rmaosSRV);
		rm.state = allCached ? MaterialLoadState::Ready : MaterialLoadState::Pending;
	}

	// Retain lightweight atlas metadata + quadPalettes on CPU; free heavy pixel arrays (~100 MB RAM saved!).
	atlasMeta_ = std::move(atlas);
	atlasMeta_.heightU16.clear();
	atlasMeta_.heightU16.shrink_to_fit();
	atlasMeta_.normalRg8.clear();
	atlasMeta_.normalRg8.shrink_to_fit();
	atlasMeta_.vertexColorRgba8.clear();
	atlasMeta_.vertexColorRgba8.shrink_to_fit();
	atlasMeta_.splatWeightsRgba8.clear();
	atlasMeta_.splatWeightsRgba8.shrink_to_fit();

	ResetRvtPoolVirtualState(ctx, farRvt_);
	if (nearRvt_.IsReadyForSampling()) {
		ResetRvtPoolVirtualState(ctx, nearRvt_);
	}
	atlasFromCache_ = fromCache;
	atlasReady_.store(true, std::memory_order_release);
	atlasUploadGeneration_.fetch_add(1u, std::memory_order_acq_rel);

	logger::info(
		"[StreamLOD] M2 Uploaded GPU terrain atlas ({}x{} [{} mips], clipmap {}x{}x{} rings, Far RVT {}x{} @ {}u, Near RVT {}x{} @ {}u, Macro {}x{} [{} land chunks], {} LTEX materials)",
		atlasMeta_.width,
		atlasMeta_.height,
		static_cast<std::uint32_t>(heightmapMaxMip_) + 1u,
		builtGridSize_,
		builtGridSize_,
		config_.numLevels,
		farRvt_.gridWidth,
		farRvt_.gridHeight,
		static_cast<std::uint32_t>(farRvt_.tileWorldSize),
		nearRvt_.gridWidth,
		nearRvt_.gridHeight,
		nearRvt_.IsReadyForSampling() ? static_cast<std::uint32_t>(nearRvt_.tileWorldSize) : 0u,
		macroAtlas_.resolution,
		macroAtlas_.resolution,
		macroAtlas_.landChunkCount,
		materials_.size());
	return true;
}

void GpuTerrainManager::ReleaseMacroAtlas()
{
	macroAtlas_.albedoRTV = nullptr;
	macroAtlas_.albedoSRV = nullptr;
	macroAtlas_.albedoTex = nullptr;
	macroAtlas_.normalRoughRTV = nullptr;
	macroAtlas_.normalRoughSRV = nullptr;
	macroAtlas_.normalRoughTex = nullptr;
	macroAtlas_.chunks.clear();
	macroAtlas_.resolution = 0u;
	macroAtlas_.chunksX = 0u;
	macroAtlas_.chunksY = 0u;
	macroAtlas_.landChunkCount = 0u;
	macroAtlas_.bakedChunkCount = 0u;
	macroAtlas_.fullDetailChunkCount = 0u;
	macroAtlas_.dirtyFramesSinceMip = 0u;
	macroAtlas_.mipsDirty = false;
}

bool GpuTerrainManager::InitMacroAtlasForAtlas(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	const WorldTerrainAtlas& atlas)
{
	if (!device || !ctx || config_.macroAtlasMode >= 3u) {
		ReleaseMacroAtlas();
		return true;
	}

	const std::uint32_t cellsX = std::max(1u, atlas.CellsX());
	const std::uint32_t cellsY = std::max(1u, atlas.CellsY());
	std::uint32_t targetRes = 2048u;
	if (config_.macroAtlasMode == 2u) {
		targetRes = 4096u;
	} else if (config_.macroAtlasMode == 1u) {
		targetRes = 2048u;
	} else {
		targetRes = (std::max(cellsX, cellsY) > 96u) ? 4096u : 2048u;
	}

	if (macroAtlas_.resolution != targetRes || !macroAtlas_.IsAllocated()) {
		ReleaseMacroAtlas();

		D3D11_TEXTURE2D_DESC td{};
		td.Width = targetRes;
		td.Height = targetRes;
		td.MipLevels = 0u;
		td.ArraySize = 1u;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.SampleDesc.Count = 1u;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;

		D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
		rtvd.Format = td.Format;
		rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		rtvd.Texture2D.MipSlice = 0u;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
		srvd.Format = td.Format;
		srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvd.Texture2D.MostDetailedMip = 0u;
		srvd.Texture2D.MipLevels = static_cast<UINT>(-1);

		if (FAILED(device->CreateTexture2D(&td, nullptr, macroAtlas_.albedoTex.put())) ||
			FAILED(device->CreateTexture2D(&td, nullptr, macroAtlas_.normalRoughTex.put())) ||
			FAILED(device->CreateRenderTargetView(macroAtlas_.albedoTex.get(), &rtvd, macroAtlas_.albedoRTV.put())) ||
			FAILED(device->CreateRenderTargetView(macroAtlas_.normalRoughTex.get(), &rtvd, macroAtlas_.normalRoughRTV.put())) ||
			FAILED(device->CreateShaderResourceView(macroAtlas_.albedoTex.get(), &srvd, macroAtlas_.albedoSRV.put())) ||
			FAILED(device->CreateShaderResourceView(macroAtlas_.normalRoughTex.get(), &srvd, macroAtlas_.normalRoughSRV.put()))) {
			ReleaseMacroAtlas();
			return false;
		}

		Util::SetResourceName(macroAtlas_.albedoTex.get(), "StreamLOD::TerrainMacroAlbedo");
		Util::SetResourceName(macroAtlas_.normalRoughTex.get(), "StreamLOD::TerrainMacroNormalRough");
		macroAtlas_.resolution = targetRes;
	}

	// Clear both targets with alpha = 0.0 in NormalRough so unbaked macro chunks cleanly fall back
	// while the continent finishes baking over the first ~1-2 seconds.
	const float clearAlbedo[4]{ 0.22f, 0.20f, 0.16f, 0.0f };
	const float clearNR[4]{ 0.5f, 0.5f, 0.88f, 0.0f };
	ctx->ClearRenderTargetView(macroAtlas_.albedoRTV.get(), clearAlbedo);
	ctx->ClearRenderTargetView(macroAtlas_.normalRoughRTV.get(), clearNR);
	ctx->GenerateMips(macroAtlas_.albedoSRV.get());
	ctx->GenerateMips(macroAtlas_.normalRoughSRV.get());

	const std::uint32_t cpc = std::max(1u, macroAtlas_.cellsPerChunk);
	macroAtlas_.chunksX = (cellsX + cpc - 1u) / cpc;
	macroAtlas_.chunksY = (cellsY + cpc - 1u) / cpc;
	macroAtlas_.chunks.assign(static_cast<std::size_t>(macroAtlas_.chunksX) * macroAtlas_.chunksY, MacroChunkState{});
	macroAtlas_.landChunkCount = 0u;
	macroAtlas_.bakedChunkCount = 0u;
	macroAtlas_.fullDetailChunkCount = 0u;
	macroAtlas_.dirtyFramesSinceMip = 0u;
	macroAtlas_.mipsDirty = false;

	const std::uint32_t spc = std::max(1u, atlas.samplesPerCell);
	const std::uint32_t step = std::max(1u, spc / 4u);
	for (std::uint32_t cy = 0u; cy < macroAtlas_.chunksY; ++cy) {
		for (std::uint32_t cx = 0u; cx < macroAtlas_.chunksX; ++cx) {
			const std::uint32_t sx0 = std::min(cx * cpc * spc, atlas.width - 1u);
			const std::uint32_t sy0 = std::min(cy * cpc * spc, atlas.height - 1u);
			const std::uint32_t sx1 = std::min((cx + 1u) * cpc * spc, atlas.width - 1u);
			const std::uint32_t sy1 = std::min((cy + 1u) * cpc * spc, atlas.height - 1u);
			bool hasLand = false;
			for (std::uint32_t sy = sy0; sy <= sy1 && !hasLand; sy += step) {
				for (std::uint32_t sx = sx0; sx <= sx1; sx += step) {
					const std::size_t idx = (static_cast<std::size_t>(sy) * atlas.width + sx) * 4u + 3u;
					if (atlas.vertexColorRgba8[idx] > 16u) {
						hasLand = true;
						break;
					}
				}
			}
			MacroChunkState& st = macroAtlas_.chunks[static_cast<std::size_t>(cy) * macroAtlas_.chunksX + cx];
			st.hasLand = hasLand;
			if (hasLand) {
				++macroAtlas_.landChunkCount;
			}
		}
	}

	return true;
}

void GpuTerrainManager::BuildTileHeightBounds(const WorldTerrainAtlas& atlas)
{
	const std::uint32_t cellsX = std::max(1u, atlas.CellsX());
	const std::uint32_t cellsY = std::max(1u, atlas.CellsY());
	boundsCellsPerTile_ = 2u;
	boundsGridW_ = (cellsX + boundsCellsPerTile_ - 1u) / boundsCellsPerTile_;
	boundsGridH_ = (cellsY + boundsCellsPerTile_ - 1u) / boundsCellsPerTile_;
	const std::size_t total = static_cast<std::size_t>(boundsGridW_) * boundsGridH_;
	boundsMinZ_.assign(total, atlas.minHeight);
	boundsMaxZ_.assign(total, atlas.maxHeight);

	const float range = std::max(1.0f, atlas.maxHeight - atlas.minHeight);
	const float inv65535 = range / 65535.0f;
	const std::uint32_t spc = std::max(1u, atlas.samplesPerCell);
	const std::uint32_t step = std::max(1u, spc / 8u); // 8 samples/cell = exact 512u bounds scan (<2 ms for Tamriel)
	const bool oceanValid = IsWaterHeightValid(atlas);

	for (std::uint32_t ty = 0u; ty < boundsGridH_; ++ty) {
		const std::uint32_t sy0 = std::min(ty * boundsCellsPerTile_ * spc, atlas.height - 1u);
		const std::uint32_t sy1 = std::min((ty + 1u) * boundsCellsPerTile_ * spc, atlas.height - 1u);
		for (std::uint32_t tx = 0u; tx < boundsGridW_; ++tx) {
			const std::uint32_t sx0 = std::min(tx * boundsCellsPerTile_ * spc, atlas.width - 1u);
			const std::uint32_t sx1 = std::min((tx + 1u) * boundsCellsPerTile_ * spc, atlas.width - 1u);

			std::uint16_t minU16 = 65535u;
			std::uint16_t maxU16 = 0u;
			for (std::uint32_t sy = sy0; sy <= sy1; sy += step) {
				const std::size_t rowOff = static_cast<std::size_t>(sy) * atlas.width;
				for (std::uint32_t sx = sx0; sx <= sx1; sx += step) {
					const std::uint16_t q = atlas.heightU16[rowOff + sx];
					minU16 = std::min(minU16, q);
					maxU16 = std::max(maxU16, q);
				}
			}
			// Always include the exact tile corners so sharp border peaks are never missed.
			const std::uint32_t cornersX[2]{ sx0, sx1 };
			const std::uint32_t cornersY[2]{ sy0, sy1 };
			for (std::uint32_t cy : cornersY) {
				const std::size_t rowOff = static_cast<std::size_t>(cy) * atlas.width;
				for (std::uint32_t cx : cornersX) {
					const std::uint16_t q = atlas.heightU16[rowOff + cx];
					minU16 = std::min(minU16, q);
					maxU16 = std::max(maxU16, q);
				}
			}

			float lo = atlas.minHeight + static_cast<float>(minU16) * inv65535;
			float hi = atlas.minHeight + static_cast<float>(maxU16) * inv65535;
			if (oceanValid) {
				lo = std::min(lo, atlas.defaultWaterHeight);
				hi = std::max(hi, atlas.defaultWaterHeight);
			}
			const std::size_t idx = static_cast<std::size_t>(ty) * boundsGridW_ + tx;
			boundsMinZ_[idx] = lo;
			boundsMaxZ_[idx] = hi;
		}
	}
}

void GpuTerrainManager::QueryWorldHeightBounds(
	float minX,
	float minY,
	float maxX,
	float maxY,
	float& outMinZ,
	float& outMaxZ) const noexcept
{
	if (boundsGridW_ == 0u || boundsGridH_ == 0u || boundsMinZ_.empty()) {
		outMinZ = atlasMeta_.minHeight - 512.0f;
		outMaxZ = atlasMeta_.maxHeight + 512.0f;
		return;
	}

	const float invTile = 1.0f / (static_cast<float>(boundsCellsPerTile_) * kCellSize);
	const float ox = atlasMeta_.WorldOriginX();
	const float oy = atlasMeta_.WorldOriginY();

	const std::int32_t tx0 = std::clamp<std::int32_t>(
		static_cast<std::int32_t>(std::floor((minX - ox) * invTile)),
		0,
		static_cast<std::int32_t>(boundsGridW_) - 1);
	const std::int32_t tx1 = std::clamp<std::int32_t>(
		static_cast<std::int32_t>(std::floor((maxX - ox) * invTile)),
		0,
		static_cast<std::int32_t>(boundsGridW_) - 1);
	const std::int32_t ty0 = std::clamp<std::int32_t>(
		static_cast<std::int32_t>(std::floor((minY - oy) * invTile)),
		0,
		static_cast<std::int32_t>(boundsGridH_) - 1);
	const std::int32_t ty1 = std::clamp<std::int32_t>(
		static_cast<std::int32_t>(std::floor((maxY - oy) * invTile)),
		0,
		static_cast<std::int32_t>(boundsGridH_) - 1);

	float lo = std::numeric_limits<float>::infinity();
	float hi = -std::numeric_limits<float>::infinity();
	for (std::int32_t ty = ty0; ty <= ty1; ++ty) {
		const std::size_t rowOff = static_cast<std::size_t>(ty) * boundsGridW_;
		for (std::int32_t tx = tx0; tx <= tx1; ++tx) {
			const std::size_t idx = rowOff + static_cast<std::size_t>(tx);
			lo = std::min(lo, boundsMinZ_[idx]);
			hi = std::max(hi, boundsMaxZ_[idx]);
		}
	}

	if (!std::isfinite(lo) || !std::isfinite(hi)) {
		lo = atlasMeta_.minHeight;
		hi = atlasMeta_.maxHeight;
	}
	// Pad conservatively for active-cell skirt depression & coarse-ring interpolation slack.
	outMinZ = lo - 512.0f;
	outMaxZ = hi + 512.0f;
}

bool GpuTerrainManager::InitRvtPoolForAtlas(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	RvtPool& pool,
	const WorldTerrainAtlas& atlas,
	const char* indirectionDebugName)
{
	if (!device || !ctx || !pool.IsPoolAllocated()) {
		return false;
	}

	const std::uint32_t cellsX = std::max(1u, atlas.CellsX());
	const std::uint32_t cellsY = std::max(1u, atlas.CellsY());
	const std::uint32_t cpt = std::max(1u, pool.cellsPerTile);
	pool.gridWidth = (cellsX + cpt - 1u) / cpt;
	pool.gridHeight = (cellsY + cpt - 1u) / cpt;
	pool.worldOriginX = atlas.WorldOriginX();
	pool.worldOriginY = atlas.WorldOriginY();
	pool.tileWorldSize = static_cast<float>(cpt) * kCellSize;

	// Precompute per-tile valid-land mask from vertexColorRgba8 alpha so empty ocean tiles never waste RVT pages.
	pool.tileHasLandMask.assign(static_cast<std::size_t>(pool.gridWidth) * pool.gridHeight, 0u);
	const std::uint32_t spc = std::max(1u, atlas.samplesPerCell);
	const std::uint32_t step = std::max(1u, spc / 4u);
	for (std::uint32_t ty = 0u; ty < pool.gridHeight; ++ty) {
		for (std::uint32_t tx = 0u; tx < pool.gridWidth; ++tx) {
			const std::uint32_t sx0 = std::min(tx * cpt * spc, atlas.width - 1u);
			const std::uint32_t sy0 = std::min(ty * cpt * spc, atlas.height - 1u);
			const std::uint32_t sx1 = std::min((tx + 1u) * cpt * spc, atlas.width - 1u);
			const std::uint32_t sy1 = std::min((ty + 1u) * cpt * spc, atlas.height - 1u);
			bool hasLand = false;
			for (std::uint32_t sy = sy0; sy <= sy1 && !hasLand; sy += step) {
				for (std::uint32_t sx = sx0; sx <= sx1; sx += step) {
					const std::size_t idx = (static_cast<std::size_t>(sy) * atlas.width + sx) * 4u + 3u;
					if (atlas.vertexColorRgba8[idx] > 16u) {
						hasLand = true;
						break;
					}
				}
			}
			pool.tileHasLandMask[static_cast<std::size_t>(ty) * pool.gridWidth + tx] = hasLand ? 1u : 0u;
		}
	}

	// Allocate RVT virtual tile indirection texture (DXGI_FORMAT_R16_UINT).
	pool.indirectionSRV = nullptr;
	pool.indirectionTex = nullptr;
	pool.indirectionCPU.assign(static_cast<std::size_t>(pool.gridWidth) * pool.gridHeight, kRvtInvalidSlice);

	D3D11_TEXTURE2D_DESC td{};
	td.Width = pool.gridWidth;
	td.Height = pool.gridHeight;
	td.MipLevels = 1u;
	td.ArraySize = 1u;
	td.Format = DXGI_FORMAT_R16_UINT;
	td.SampleDesc.Count = 1u;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA init{
		pool.indirectionCPU.data(),
		pool.gridWidth * static_cast<UINT>(sizeof(std::uint16_t)),
		pool.gridWidth * pool.gridHeight * static_cast<UINT>(sizeof(std::uint16_t))
	};
	if (FAILED(device->CreateTexture2D(&td, &init, pool.indirectionTex.put())) ||
		FAILED(device->CreateShaderResourceView(pool.indirectionTex.get(), nullptr, pool.indirectionSRV.put()))) {
		logger::error("[StreamLOD] M2 Failed to create {} ({}x{})", indirectionDebugName, pool.gridWidth, pool.gridHeight);
		return false;
	}
	Util::SetResourceName(pool.indirectionTex.get(), indirectionDebugName);
	return true;
}

void GpuTerrainManager::ResetRvtPoolVirtualState(ID3D11DeviceContext* ctx, RvtPool& pool)
{
	pool.tiles.assign(static_cast<std::size_t>(pool.gridWidth) * pool.gridHeight, RvtTileState{});
	pool.indirectionCPU.assign(static_cast<std::size_t>(pool.gridWidth) * pool.gridHeight, kRvtInvalidSlice);
	for (auto& s : pool.slices) {
		s.ownerTileX = -1;
		s.ownerTileY = -1;
		s.lastUsedFrame = 0u;
		s.provisional = false;
	}
	pool.evictions = 0u;
	UploadRvtIndirectionTexture(ctx, pool);
}

void GpuTerrainManager::UploadRvtIndirectionTexture(ID3D11DeviceContext* ctx, const RvtPool& pool)
{
	if (!ctx || !pool.indirectionTex || pool.indirectionCPU.empty() || pool.gridWidth == 0u) {
		return;
	}
	ctx->UpdateSubresource(
		pool.indirectionTex.get(),
		0u,
		nullptr,
		pool.indirectionCPU.data(),
		pool.gridWidth * static_cast<UINT>(sizeof(std::uint16_t)),
		0u);
}

void GpuTerrainManager::TexWorkerLoop(std::stop_token st)
{
	constexpr std::size_t kMaxMaterialUploadQueueDepth = 8u;
	while (!st.stop_requested()) {
		MaterialReadJob job{};
		{
			std::unique_lock lk(texQueueMutex_);
			texQueueCv_.wait(lk, st, [&]() {
				return !materialReadQueue_.empty() && materialUploadQueue_.size() < kMaxMaterialUploadQueueDepth;
			});
			if (st.stop_requested()) {
				break;
			}
			job = std::move(materialReadQueue_.front());
			materialReadQueue_.pop_front();
		}
		if (job.generation != generation_.load(std::memory_order_acquire)) {
			continue;
		}
		ProcessMaterialReadJob(std::move(job));
	}
}

void GpuTerrainManager::ProcessMaterialReadJob(MaterialReadJob&& job)
{
	ReadyMaterialUpload upload{};
	upload.generation = job.generation;
	upload.materialIndex = job.materialIndex;
	upload.diffusePath = std::move(job.diffusePath);
	upload.normalPath = std::move(job.normalPath);
	upload.rmaosPath = std::move(job.rmaosPath);

	if (vfs_) {
		const auto needsRead = [&](const std::string& p) -> bool {
			if (p.empty()) return false;
			std::scoped_lock lk(texSeenMutex_);
			return knownTextures_.find(p) == knownTextures_.end();
		};
		if (needsRead(upload.diffusePath)) {
			if (auto d = vfs_->ReadFile(upload.diffusePath)) {
				upload.diffuseDds = std::move(*d);
			}
		}
		if (needsRead(upload.normalPath)) {
			if (auto n = vfs_->ReadFile(upload.normalPath)) {
				upload.normalDds = std::move(*n);
			}
		}
		if (needsRead(upload.rmaosPath)) {
			if (auto r = vfs_->ReadFile(upload.rmaosPath)) {
				upload.rmaosDds = std::move(*r);
			}
		}
	}

	if (job.generation != generation_.load(std::memory_order_acquire)) {
		return;
	}

	std::scoped_lock lk(texQueueMutex_);
	materialUploadQueue_.push_back(std::move(upload));
}

winrt::com_ptr<ID3D11ShaderResourceView> GpuTerrainManager::AcquireOrUploadTexture(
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

void GpuTerrainManager::DrainReadyMaterialUploads(ID3D11Device* device, std::uint32_t maxUploads)
{
	const std::uint64_t liveGen = generation_.load(std::memory_order_acquire);
	std::uint32_t uploaded = 0u;
	bool anyBecameReady = false;

	bool poppedAny = false;
	while (uploaded < maxUploads) {
		ReadyMaterialUpload job{};
		{
			std::scoped_lock lk(texQueueMutex_);
			if (materialUploadQueue_.empty()) {
				break;
			}
			job = std::move(materialUploadQueue_.front());
			materialUploadQueue_.pop_front();
			poppedAny = true;
		}
		if (job.generation != liveGen || job.materialIndex >= materials_.size()) {
			continue;
		}

		ResidentMaterial& rm = materials_[job.materialIndex];
		rm.diffuseSRV = AcquireOrUploadTexture(device, job.diffusePath, job.diffuseDds, config_.maxLayerTexDim);
		rm.normalSRV = AcquireOrUploadTexture(device, job.normalPath, job.normalDds, config_.maxLayerTexDim);
		rm.rmaosSRV = AcquireOrUploadTexture(device, job.rmaosPath, job.rmaosDds, config_.maxLayerTexDim);
		rm.state = rm.diffuseSRV ? MaterialLoadState::Ready : MaterialLoadState::Failed;
		anyBecameReady = true;
		++uploaded;
	}
	if (poppedAny) {
		texQueueCv_.notify_one();
	}

	// Any provisionally baked RVT slice (Near or Far) or Macro Atlas chunk whose materials are now loaded becomes eligible for full-detail upgrade!
	if (anyBecameReady) {
		MarkUpgradesForPool(nearRvt_);
		MarkUpgradesForPool(farRvt_);
		MarkUpgradesForMacroAtlas();
	}
}

void GpuTerrainManager::MarkUpgradesForMacroAtlas()
{
	if (!macroAtlas_.IsAllocated() || macroAtlas_.chunks.empty() || macroAtlas_.chunksX == 0u) {
		return;
	}
	for (std::size_t idx = 0; idx < macroAtlas_.chunks.size(); ++idx) {
		MacroChunkState& st = macroAtlas_.chunks[idx];
		if (st.baked && st.provisional && !st.needsUpgrade) {
			const std::uint32_t cx = static_cast<std::uint32_t>(idx % macroAtlas_.chunksX);
			const std::uint32_t cy = static_cast<std::uint32_t>(idx / macroAtlas_.chunksX);
			if (AreMacroChunkMaterialsReady(cx, cy)) {
				st.needsUpgrade = true;
			}
		}
	}
}

void GpuTerrainManager::EnqueueMaterialsForMacroChunk(std::uint32_t chunkX, std::uint32_t chunkY)
{
	if (atlasMeta_.quadsX == 0u || atlasMeta_.quadsY == 0u || atlasMeta_.quadPalettes.empty()) {
		return;
	}
	const std::uint32_t quadsPerChunk = macroAtlas_.cellsPerChunk * 2u;
	const std::uint32_t qStartX = std::min(chunkX * quadsPerChunk, atlasMeta_.quadsX - 1u);
	const std::uint32_t qEndX = std::min((chunkX + 1u) * quadsPerChunk, atlasMeta_.quadsX);
	const std::uint32_t qStartY = std::min(chunkY * quadsPerChunk, atlasMeta_.quadsY - 1u);
	const std::uint32_t qEndY = std::min((chunkY + 1u) * quadsPerChunk, atlasMeta_.quadsY);
	const std::uint64_t liveGen = generation_.load(std::memory_order_acquire);

	std::vector<MaterialReadJob> newJobs;
	for (std::uint32_t qy = qStartY; qy < qEndY; ++qy) {
		for (std::uint32_t qx = qStartX; qx < qEndX; ++qx) {
			const TerrainQuadPalette& pal = atlasMeta_.quadPalettes[static_cast<std::size_t>(qy) * atlasMeta_.quadsX + qx];
			for (std::uint16_t matIdx : pal.layerIndices) {
				if (matIdx == kInvalidTerrainMaterial || matIdx >= materials_.size()) {
					continue;
				}
				ResidentMaterial& rm = materials_[matIdx];
				if (rm.state != MaterialLoadState::Pending) {
					continue;
				}
				rm.state = MaterialLoadState::Queued;
				MaterialReadJob j{};
				j.generation = liveGen;
				j.materialIndex = matIdx;
				j.diffusePath = rm.info.diffusePath;
				j.normalPath = rm.info.normalPath;
				j.rmaosPath = rm.info.rmaosPath;
				newJobs.push_back(std::move(j));
			}
		}
	}

	if (!newJobs.empty()) {
		{
			std::scoped_lock lk(texQueueMutex_);
			for (auto& j : newJobs) {
				materialReadQueue_.push_back(std::move(j));
			}
		}
		texQueueCv_.notify_all();
	}
}

void GpuTerrainManager::EnqueueRemainingWorldMaterials(std::uint32_t maxEnqueue)
{
	if (materials_.empty() || materialPrefetchCursor_ >= materials_.size() || maxEnqueue == 0u) {
		return;
	}
	{
		std::scoped_lock lk(texQueueMutex_);
		if (materialReadQueue_.size() >= 24u) {
			return;
		}
	}

	const std::uint64_t liveGen = generation_.load(std::memory_order_acquire);
	std::vector<MaterialReadJob> newJobs;
	newJobs.reserve(maxEnqueue);

	while (materialPrefetchCursor_ < materials_.size() && newJobs.size() < maxEnqueue) {
		const std::uint32_t matIdx = materialPrefetchCursor_++;
		ResidentMaterial& rm = materials_[matIdx];
		if (rm.state != MaterialLoadState::Pending) {
			continue;
		}
		rm.state = MaterialLoadState::Queued;
		MaterialReadJob j{};
		j.generation = liveGen;
		j.materialIndex = matIdx;
		j.diffusePath = rm.info.diffusePath;
		j.normalPath = rm.info.normalPath;
		j.rmaosPath = rm.info.rmaosPath;
		newJobs.push_back(std::move(j));
	}

	if (!newJobs.empty()) {
		{
			std::scoped_lock lk(texQueueMutex_);
			for (auto& j : newJobs) {
				materialReadQueue_.push_back(std::move(j));
			}
		}
		texQueueCv_.notify_all();
	}
}

bool GpuTerrainManager::AreMacroChunkMaterialsReady(std::uint32_t chunkX, std::uint32_t chunkY) const noexcept
{
	if (atlasMeta_.quadsX == 0u || atlasMeta_.quadsY == 0u || atlasMeta_.quadPalettes.empty()) {
		return true;
	}
	const std::uint32_t quadsPerChunk = macroAtlas_.cellsPerChunk * 2u;
	const std::uint32_t qStartX = std::min(chunkX * quadsPerChunk, atlasMeta_.quadsX - 1u);
	const std::uint32_t qEndX = std::min((chunkX + 1u) * quadsPerChunk, atlasMeta_.quadsX);
	const std::uint32_t qStartY = std::min(chunkY * quadsPerChunk, atlasMeta_.quadsY - 1u);
	const std::uint32_t qEndY = std::min((chunkY + 1u) * quadsPerChunk, atlasMeta_.quadsY);

	for (std::uint32_t qy = qStartY; qy < qEndY; ++qy) {
		for (std::uint32_t qx = qStartX; qx < qEndX; ++qx) {
			const TerrainQuadPalette& pal = atlasMeta_.quadPalettes[static_cast<std::size_t>(qy) * atlasMeta_.quadsX + qx];
			for (std::uint16_t matIdx : pal.layerIndices) {
				if (matIdx == kInvalidTerrainMaterial || matIdx >= materials_.size()) {
					continue;
				}
				const MaterialLoadState st = materials_[matIdx].state;
				if (st == MaterialLoadState::Pending || st == MaterialLoadState::Queued) {
					return false;
				}
			}
		}
	}
	return true;
}

bool GpuTerrainManager::BakeMacroChunksBatch(
	ID3D11DeviceContext* ctx,
	std::span<const std::pair<std::uint32_t, std::uint32_t>> chunkCoords,
	std::vector<bool>& outProvisionals)
{
	outProvisionals.assign(chunkCoords.size(), false);
	if (!ctx || chunkCoords.empty() || !macroAtlas_.IsAllocated() ||
		!srvSplatWeights_ || !srvVertexColor_ || !srvWorldNormal_) {
		return false;
	}

	ID3D11VertexShader* bakeVS = GetRvtBakeVS();
	ID3D11PixelShader* bakePS = GetRvtBakePS();
	if (!bakeVS || !bakePS) {
		return false;
	}

	streamlod::host::ScopedD3D11StateGuard stateGuard(ctx);

	ID3D11ShaderResourceView* nullPs15[15]{};
	ctx->PSSetShaderResources(0, 15, nullPs15);
	ctx->GSSetShader(nullptr, nullptr, 0);
	ctx->HSSetShader(nullptr, nullptr, 0);
	ctx->DSSetShader(nullptr, nullptr, 0);

	ID3D11RenderTargetView* rtvs[2]{ macroAtlas_.albedoRTV.get(), macroAtlas_.normalRoughRTV.get() };
	ctx->OMSetRenderTargets(2, rtvs, nullptr);

	const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	ctx->OMSetBlendState(blendStateOpaque_.get(), blendFactor, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(dsStateDisabled_.get(), 0u);
	ctx->RSSetState(rsStateDoubleSided_.get());

	const D3D11_VIEWPORT vp{
		0.0f,
		0.0f,
		static_cast<float>(macroAtlas_.resolution),
		static_cast<float>(macroAtlas_.resolution),
		0.0f,
		1.0f
	};
	ctx->RSSetViewports(1, &vp);

	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(bakeVS, nullptr, 0);
	ctx->PSSetShader(bakePS, nullptr, 0);

	ID3D11Buffer* bakeCB[1]{ rvtBakeCB_->CB() };
	ctx->VSSetConstantBuffers(0, 1, bakeCB);
	ctx->PSSetConstantBuffers(0, 1, bakeCB);

	ID3D11SamplerState* bakeSamplers[2]{ anisoWrapSampler_.get(), linearClampSampler_.get() };
	ctx->PSSetSamplers(0, 2, bakeSamplers);

	ID3D11ShaderResourceView* atlasSRVs[3]{
		srvSplatWeights_.get(),
		srvVertexColor_.get(),
		srvWorldNormal_.get()
	};
	ctx->PSSetShaderResources(12, 3, atlasSRVs);

	const float atlasWorldMinX = atlasMeta_.WorldOriginX();
	const float atlasWorldMinY = atlasMeta_.WorldOriginY();
	const float atlasExtentX = std::max(1.0f, atlasMeta_.WorldExtentX());
	const float atlasExtentY = std::max(1.0f, atlasMeta_.WorldExtentY());
	const float atlasInvExtentX = 1.0f / atlasExtentX;
	const float atlasInvExtentY = 1.0f / atlasExtentY;

	const float quadWorldSize = kCellSize * 0.5f;
	const std::uint32_t quadsPerChunk = macroAtlas_.cellsPerChunk * 2u;
	const float invSplatW = 1.0f / static_cast<float>(std::max(1u, atlasMeta_.splatWidth));
	const float invSplatH = 1.0f / static_cast<float>(std::max(1u, atlasMeta_.splatHeight));

	static_assert(WorldTerrainAtlas::kSplatSamplesPerQuad == 9u, "Expected 9x9 unshared per-quadrant splat layout");
	constexpr float kSplatStep = static_cast<float>(WorldTerrainAtlas::kSplatSamplesPerQuad);
	constexpr float kSplatMaxCenter = kSplatStep - 0.5f;

	for (std::size_t ci = 0; ci < chunkCoords.size(); ++ci) {
		const auto [chunkX, chunkY] = chunkCoords[ci];
		const std::uint32_t qStartX = chunkX * quadsPerChunk;
		const std::uint32_t qEndX = std::min(qStartX + quadsPerChunk, atlasMeta_.quadsX);
		const std::uint32_t qStartY = chunkY * quadsPerChunk;
		const std::uint32_t qEndY = std::min(qStartY + quadsPerChunk, atlasMeta_.quadsY);

		bool anyPending = false;
		for (std::uint32_t qy = qStartY; qy < qEndY; ++qy) {
			const float qMinY = atlasWorldMinY + static_cast<float>(qy) * quadWorldSize;
			const float qMaxY = qMinY + quadWorldSize;
			const float v0 = (qMinY - atlasWorldMinY) * atlasInvExtentY;
			const float v1 = (qMaxY - atlasWorldMinY) * atlasInvExtentY;

			for (std::uint32_t qx = qStartX; qx < qEndX; ++qx) {
				const float qMinX = atlasWorldMinX + static_cast<float>(qx) * quadWorldSize;
				const float qMaxX = qMinX + quadWorldSize;
				const float u0 = (qMinX - atlasWorldMinX) * atlasInvExtentX;
				const float u1 = (qMaxX - atlasWorldMinX) * atlasInvExtentX;

				const TerrainQuadPalette& pal = atlasMeta_.quadPalettes[static_cast<std::size_t>(qy) * atlasMeta_.quadsX + qx];

				ID3D11ShaderResourceView* layerSRVs[12]{};
				std::uint32_t layerFlags = 0u;
				float roughScale[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
				float roughOffset[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
				float specExp[4]{ 30.0f, 30.0f, 30.0f, 30.0f };

				for (std::uint32_t li = 0u; li < 4u; ++li) {
					const std::uint16_t matIdx = pal.layerIndices[li];
					ID3D11ShaderResourceView* diff = fallbackDiffuseSRV_.get();
					ID3D11ShaderResourceView* norm = fallbackFlatNormalSRV_.get();
					ID3D11ShaderResourceView* rmaos = fallbackRmaosSRV_.get();

					if (matIdx != kInvalidTerrainMaterial && matIdx < materials_.size()) {
						const ResidentMaterial& rm = materials_[matIdx];
						layerFlags |= (1u << li);
						if (rm.state == MaterialLoadState::Pending || rm.state == MaterialLoadState::Queued) {
							anyPending = true;
						}
						if (rm.diffuseSRV) {
							diff = rm.diffuseSRV.get();
						}
						if (rm.normalSRV) {
							norm = rm.normalSRV.get();
							layerFlags |= (1u << (8u + li));
						}
						if (rm.info.isTruePbr) {
							layerFlags |= (1u << (4u + li));
						}
						if (rm.rmaosSRV) {
							rmaos = rm.rmaosSRV.get();
							layerFlags |= (1u << (12u + li));
						}
						roughScale[li] = rm.info.roughnessScale;
						roughOffset[li] = rm.info.roughnessOffset;
						specExp[li] = rm.info.specularExponent;
					}
					layerSRVs[li] = diff;
					layerSRVs[4u + li] = norm;
					layerSRVs[8u + li] = rmaos;
				}
				if ((layerFlags & 0xFu) == 0u) {
					layerFlags |= 1u;
				}
				if (lastStochasticTilingEnabled_) {
					layerFlags |= (1u << 16u);
				}

				TerrainRvtBakeCB cb{};
				cb.ndcMin[0] = u0 * 2.0f - 1.0f;
				cb.ndcMin[1] = 1.0f - v0 * 2.0f;
				cb.ndcMax[0] = u1 * 2.0f - 1.0f;
				cb.ndcMax[1] = 1.0f - v1 * 2.0f;
				cb.worldMin[0] = qMinX;
				cb.worldMin[1] = qMinY;
				cb.worldSize[0] = quadWorldSize;
				cb.worldSize[1] = quadWorldSize;
				cb.atlasWorldMin[0] = atlasWorldMinX;
				cb.atlasWorldMin[1] = atlasWorldMinY;
				cb.atlasInvWorldSize[0] = atlasInvExtentX;
				cb.atlasInvWorldSize[1] = atlasInvExtentY;
				cb.atlasTexSize[0] = static_cast<float>(atlasMeta_.width);
				cb.atlasTexSize[1] = static_cast<float>(atlasMeta_.height);
				cb.atlasInvTexSize[0] = 1.0f / static_cast<float>(std::max(1u, atlasMeta_.width));
				cb.atlasInvTexSize[1] = 1.0f / static_cast<float>(std::max(1u, atlasMeta_.height));
				cb.splatUvMin[0] = (static_cast<float>(qx) * kSplatStep + 0.5f) * invSplatW;
				cb.splatUvMin[1] = (static_cast<float>(qy) * kSplatStep + 0.5f) * invSplatH;
				cb.splatUvMax[0] = (static_cast<float>(qx) * kSplatStep + kSplatMaxCenter) * invSplatW;
				cb.splatUvMax[1] = (static_cast<float>(qy) * kSplatStep + kSplatMaxCenter) * invSplatH;
				cb.splatTexSize[0] = static_cast<float>(atlasMeta_.splatWidth);
				cb.splatTexSize[1] = static_cast<float>(atlasMeta_.splatHeight);
				cb.splatInvTexSize[0] = invSplatW;
				cb.splatInvTexSize[1] = invSplatH;
				cb.uvScalePerWorldUnit = config_.textureRepeatsPerCell * kInvCellSize;
				cb.detailNormalStrength = config_.detailNormalStrength;
				cb.macroNoiseStrength = config_.macroNoiseStrength;
				cb.layerFlagsMask = layerFlags;
				for (std::uint32_t li = 0u; li < 4u; ++li) {
					cb.layerRoughnessScale[li] = roughScale[li];
					cb.layerRoughnessOffset[li] = roughOffset[li];
					cb.layerSpecExponent[li] = specExp[li];
				}

				rvtBakeCB_->Update(cb);
				ctx->PSSetShaderResources(0, 12, layerSRVs);
				ctx->Draw(6u, 0u);
			}
		}
		outProvisionals[ci] = anyPending;
	}

	ID3D11RenderTargetView* nullRtvs[2]{ nullptr, nullptr };
	ctx->OMSetRenderTargets(2, nullRtvs, nullptr);
	ctx->PSSetShaderResources(0, 15, nullPs15);
	return true;
}

void GpuTerrainManager::TickMacroAtlas(
	ID3D11DeviceContext* ctx,
	const Vec3& cameraPos,
	const FrustumPlanes* frustum,
	std::uint32_t maxChunksThisFrame)
{
	if (!ctx || !macroAtlas_.IsAllocated() || macroAtlas_.chunks.empty() || macroAtlas_.landChunkCount == 0u) {
		return;
	}

	// Fast path: once 100% of land chunks are full-detail baked and mips are clean, cost is 0.00 ms!
	if (macroAtlas_.fullDetailChunkCount >= macroAtlas_.landChunkCount && !macroAtlas_.mipsDirty) {
		return;
	}

	struct MacroCandidate
	{
		std::uint32_t cx = 0u;
		std::uint32_t cy = 0u;
		float distSq = 0.0f;
		bool inFrustum = false;
		bool isUpgrade = false;
	};

	const float chunkWorld = static_cast<float>(macroAtlas_.cellsPerChunk) * kCellSize;
	const float ox = atlasMeta_.WorldOriginX();
	const float oy = atlasMeta_.WorldOriginY();

	std::vector<MacroCandidate> candidates;
	candidates.reserve(128u);

	for (std::uint32_t cy = 0u; cy < macroAtlas_.chunksY; ++cy) {
		const float minY = oy + static_cast<float>(cy) * chunkWorld;
		const float maxY = minY + chunkWorld;
		const float midY = 0.5f * (minY + maxY);
		for (std::uint32_t cx = 0u; cx < macroAtlas_.chunksX; ++cx) {
			MacroChunkState& st = macroAtlas_.chunks[static_cast<std::size_t>(cy) * macroAtlas_.chunksX + cx];
			if (!st.hasLand) {
				continue;
			}
			if (st.baked && !st.needsUpgrade) {
				continue;
			}
			if (!st.baked && st.firstWantedFrame == 0u) {
				st.firstWantedFrame = rvtTickFrame_;
			}

			const float minX = ox + static_cast<float>(cx) * chunkWorld;
			const float maxX = minX + chunkWorld;
			const float midX = 0.5f * (minX + maxX);
			const float dx = midX - cameraPos.x;
			const float dy = midY - cameraPos.y;

			bool inFrustum = false;
			if (frustum) {
				float minZ = atlasMeta_.minHeight;
				float maxZ = atlasMeta_.maxHeight;
				QueryWorldHeightBounds(minX, minY, maxX, maxY, minZ, maxZ);
				const Aabb box{ { minX, minY, minZ }, { maxX, maxY, maxZ } };
				inFrustum = frustum->IntersectsAabb(box);
			}

			candidates.push_back({ cx, cy, dx * dx + dy * dy, inFrustum, st.baked });
		}
	}

	if (!candidates.empty() && maxChunksThisFrame > 0u) {
		std::sort(candidates.begin(), candidates.end(), [](const MacroCandidate& a, const MacroCandidate& b) {
			if (a.inFrustum != b.inFrustum) return a.inFrustum; // Visible horizon skyline FIRST!
			if (a.isUpgrade != b.isUpgrade) return !a.isUpgrade;
			return a.distSq < b.distSq;
		});

		std::vector<std::pair<std::uint32_t, std::uint32_t>> batch;
		batch.reserve(maxChunksThisFrame);

		std::uint32_t prefetched = 0u;
		for (const MacroCandidate& cand : candidates) {
			if (batch.size() >= maxChunksThisFrame) {
				break;
			}
			const std::size_t idx = static_cast<std::size_t>(cand.cy) * macroAtlas_.chunksX + cand.cx;
			const MacroChunkState& st = macroAtlas_.chunks[idx];
			const bool ready = AreMacroChunkMaterialsReady(cand.cx, cand.cy);
			if (!ready) {
				if (prefetched < 8u) {
					EnqueueMaterialsForMacroChunk(cand.cx, cand.cy);
					++prefetched;
				}
				if (cand.isUpgrade || (rvtTickFrame_ - st.firstWantedFrame) < kProvisionalWaitFrames) {
					continue;
				}
			}
			batch.emplace_back(cand.cx, cand.cy);
		}

		if (!batch.empty()) {
			std::vector<bool> provisionals;
			if (BakeMacroChunksBatch(ctx, batch, provisionals)) {
				for (std::size_t i = 0; i < batch.size(); ++i) {
					const auto [cx, cy] = batch[i];
					MacroChunkState& st = macroAtlas_.chunks[static_cast<std::size_t>(cy) * macroAtlas_.chunksX + cx];
					const bool wasBaked = st.baked;
					const bool wasFull = st.baked && !st.provisional;
					st.baked = true;
					st.provisional = provisionals[i];
					st.needsUpgrade = false;
					if (!wasBaked) {
						++macroAtlas_.bakedChunkCount;
					}
					if (!wasFull && !st.provisional) {
						++macroAtlas_.fullDetailChunkCount;
					} else if (wasFull && st.provisional && macroAtlas_.fullDetailChunkCount > 0u) {
						--macroAtlas_.fullDetailChunkCount;
					}
				}
				macroAtlas_.mipsDirty = true;
			}
		}
	}

	if (macroAtlas_.mipsDirty) {
		++macroAtlas_.dirtyFramesSinceMip;
		const bool finishedAll = (macroAtlas_.fullDetailChunkCount >= macroAtlas_.landChunkCount);
		const bool firstBurst = (macroAtlas_.bakedChunkCount <= std::max(8u, maxChunksThisFrame * 2u));
		if (finishedAll || firstBurst || macroAtlas_.dirtyFramesSinceMip >= 12u) {
			ctx->GenerateMips(macroAtlas_.albedoSRV.get());
			ctx->GenerateMips(macroAtlas_.normalRoughSRV.get());
			macroAtlas_.mipsDirty = false;
			macroAtlas_.dirtyFramesSinceMip = 0u;
		}
	}
}

void GpuTerrainManager::MarkUpgradesForPool(RvtPool& pool)
{
	if (pool.gridWidth == 0u || pool.tiles.empty() || pool.slices.empty()) {
		return;
	}
	for (std::size_t idx = 0; idx < pool.tiles.size(); ++idx) {
		RvtTileState& ts = pool.tiles[idx];
		if (ts.physicalSlice != kRvtInvalidSlice &&
			ts.physicalSlice < pool.slices.size() &&
			pool.slices[ts.physicalSlice].provisional) {
			const std::uint32_t tx = static_cast<std::uint32_t>(idx % pool.gridWidth);
			const std::uint32_t ty = static_cast<std::uint32_t>(idx / pool.gridWidth);
			if (AreTileMaterialsReady(pool, tx, ty)) {
				ts.needsUpgrade = true;
			}
		}
	}
}

bool GpuTerrainManager::TileHasValidLand(const RvtPool& pool, std::uint32_t tileX, std::uint32_t tileY) const noexcept
{
	if (tileX >= pool.gridWidth || tileY >= pool.gridHeight) {
		return false;
	}
	const std::size_t idx = static_cast<std::size_t>(tileY) * pool.gridWidth + tileX;
	return idx < pool.tileHasLandMask.size() && pool.tileHasLandMask[idx] != 0u;
}

void GpuTerrainManager::EnqueueMaterialsForTile(const RvtPool& pool, std::uint32_t tileX, std::uint32_t tileY)
{
	const std::uint32_t quadsPerTile = pool.cellsPerTile * 2u;
	const std::int32_t qStartX = static_cast<std::int32_t>(tileX * quadsPerTile) - 1;
	const std::int32_t qEndX = static_cast<std::int32_t>((tileX + 1u) * quadsPerTile);
	const std::int32_t qStartY = static_cast<std::int32_t>(tileY * quadsPerTile) - 1;
	const std::int32_t qEndY = static_cast<std::int32_t>((tileY + 1u) * quadsPerTile);
	const std::uint64_t liveGen = generation_.load(std::memory_order_acquire);

	std::vector<MaterialReadJob> newJobs;
	for (std::int32_t qy = qStartY; qy <= qEndY; ++qy) {
		const std::uint32_t cqy = static_cast<std::uint32_t>(std::clamp<std::int32_t>(qy, 0, static_cast<std::int32_t>(atlasMeta_.quadsY) - 1));
		for (std::int32_t qx = qStartX; qx <= qEndX; ++qx) {
			const std::uint32_t cqx = static_cast<std::uint32_t>(std::clamp<std::int32_t>(qx, 0, static_cast<std::int32_t>(atlasMeta_.quadsX) - 1));
			const TerrainQuadPalette& pal = atlasMeta_.quadPalettes[static_cast<std::size_t>(cqy) * atlasMeta_.quadsX + cqx];
			for (std::uint16_t matIdx : pal.layerIndices) {
				if (matIdx == kInvalidTerrainMaterial || matIdx >= materials_.size()) {
					continue;
				}
				ResidentMaterial& rm = materials_[matIdx];
				if (rm.state != MaterialLoadState::Pending) {
					continue;
				}
				rm.state = MaterialLoadState::Queued;
				MaterialReadJob j{};
				j.generation = liveGen;
				j.materialIndex = matIdx;
				j.diffusePath = rm.info.diffusePath;
				j.normalPath = rm.info.normalPath;
				j.rmaosPath = rm.info.rmaosPath;
				newJobs.push_back(std::move(j));
			}
		}
	}

	if (!newJobs.empty()) {
		{
			std::scoped_lock lk(texQueueMutex_);
			for (auto& j : newJobs) {
				materialReadQueue_.push_back(std::move(j));
			}
		}
		texQueueCv_.notify_all();
	}
}

bool GpuTerrainManager::AreTileMaterialsReady(const RvtPool& pool, std::uint32_t tileX, std::uint32_t tileY) const noexcept
{
	const std::uint32_t quadsPerTile = pool.cellsPerTile * 2u;
	const std::int32_t qStartX = static_cast<std::int32_t>(tileX * quadsPerTile) - 1;
	const std::int32_t qEndX = static_cast<std::int32_t>((tileX + 1u) * quadsPerTile);
	const std::int32_t qStartY = static_cast<std::int32_t>(tileY * quadsPerTile) - 1;
	const std::int32_t qEndY = static_cast<std::int32_t>((tileY + 1u) * quadsPerTile);

	for (std::int32_t qy = qStartY; qy <= qEndY; ++qy) {
		const std::uint32_t cqy = static_cast<std::uint32_t>(std::clamp<std::int32_t>(qy, 0, static_cast<std::int32_t>(atlasMeta_.quadsY) - 1));
		for (std::int32_t qx = qStartX; qx <= qEndX; ++qx) {
			const std::uint32_t cqx = static_cast<std::uint32_t>(std::clamp<std::int32_t>(qx, 0, static_cast<std::int32_t>(atlasMeta_.quadsX) - 1));
			const TerrainQuadPalette& pal = atlasMeta_.quadPalettes[static_cast<std::size_t>(cqy) * atlasMeta_.quadsX + cqx];
			for (std::uint16_t matIdx : pal.layerIndices) {
				if (matIdx == kInvalidTerrainMaterial || matIdx >= materials_.size()) {
					continue;
				}
				const MaterialLoadState st = materials_[matIdx].state;
				if (st == MaterialLoadState::Pending || st == MaterialLoadState::Queued) {
					return false;
				}
			}
		}
	}
	return true;
}

std::uint16_t GpuTerrainManager::SelectOrEvictRvtSlice(
	RvtPool& pool,
	std::uint32_t tileX,
	std::uint32_t tileY,
	std::int32_t camTileX,
	std::int32_t camTileY,
	bool& outEvicted,
	std::int32_t& outOldTileX,
	std::int32_t& outOldTileY)
{
	outEvicted = false;
	outOldTileX = -1;
	outOldTileY = -1;

	const std::size_t tileIdx = static_cast<std::size_t>(tileY) * pool.gridWidth + tileX;
	if (pool.tiles[tileIdx].physicalSlice != kRvtInvalidSlice) {
		return pool.tiles[tileIdx].physicalSlice;
	}

	// 1. Prefer any unowned physical slice first.
	for (std::uint32_t s = 0u; s < pool.slices.size(); ++s) {
		if (pool.slices[s].ownerTileX < 0) {
			return static_cast<std::uint16_t>(s);
		}
	}

	// 2. Pool is full: LRU + farthest-from-camera eviction (never evict a slice closer than the new tile!).
	const std::int64_t newDx = static_cast<std::int64_t>(tileX) - camTileX;
	const std::int64_t newDy = static_cast<std::int64_t>(tileY) - camTileY;
	const std::int64_t newDistSq = newDx * newDx + newDy * newDy;

	std::uint32_t bestSlice = UINT32_MAX;
	std::uint64_t oldestFrame = UINT64_MAX;
	std::int64_t bestDistSq = -1;

	for (std::uint32_t s = 0u; s < pool.slices.size(); ++s) {
		const RvtPhysicalSlice& sl = pool.slices[s];
		const std::int64_t dx = static_cast<std::int64_t>(sl.ownerTileX) - camTileX;
		const std::int64_t dy = static_cast<std::int64_t>(sl.ownerTileY) - camTileY;
		const std::int64_t distSq = dx * dx + dy * dy;
		if (distSq <= newDistSq && sl.lastUsedFrame + 30u >= rvtTickFrame_) {
			continue; // Protect closer, actively viewed tiles from thrashing
		}
		if (sl.lastUsedFrame < oldestFrame || (sl.lastUsedFrame == oldestFrame && distSq > bestDistSq)) {
			oldestFrame = sl.lastUsedFrame;
			bestDistSq = distSq;
			bestSlice = s;
		}
	}

	if (bestSlice == UINT32_MAX) {
		return kRvtInvalidSlice;
	}

	outEvicted = true;
	outOldTileX = pool.slices[bestSlice].ownerTileX;
	outOldTileY = pool.slices[bestSlice].ownerTileY;
	return static_cast<std::uint16_t>(bestSlice);
}

bool GpuTerrainManager::BakeRvtSlice(
	ID3D11DeviceContext* ctx,
	RvtPool& pool,
	std::uint32_t tileX,
	std::uint32_t tileY,
	std::uint16_t sliceIndex,
	bool& outIsProvisional)
{
	if (!ctx || sliceIndex >= pool.slices.size() || !srvSplatWeights_ || !srvVertexColor_ || !srvWorldNormal_) {
		return false;
	}

	ID3D11VertexShader* bakeVS = GetRvtBakeVS();
	ID3D11PixelShader* bakePS = GetRvtBakePS();
	if (!bakeVS || !bakePS) {
		return false;
	}

	RvtPhysicalSlice& slice = pool.slices[sliceIndex];
	if (!slice.albedoRTV || !slice.normalRoughRTV) {
		return false;
	}

	streamlod::host::ScopedD3D11StateGuard stateGuard(ctx);

	// Unbind RVT arrays from PS and clear unused shader stages before binding a slice as RTV (zero D3D11 hazard).
	ID3D11ShaderResourceView* nullPs15[15]{};
	ctx->PSSetShaderResources(0, 15, nullPs15);
	ctx->GSSetShader(nullptr, nullptr, 0);
	ctx->HSSetShader(nullptr, nullptr, 0);
	ctx->DSSetShader(nullptr, nullptr, 0);

	ID3D11RenderTargetView* rtvs[2]{ slice.albedoRTV.get(), slice.normalRoughRTV.get() };
	ctx->OMSetRenderTargets(2, rtvs, nullptr);

	const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	ctx->OMSetBlendState(blendStateOpaque_.get(), blendFactor, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(dsStateDisabled_.get(), 0u);
	ctx->RSSetState(rsStateDoubleSided_.get());

	const D3D11_VIEWPORT vp{
		0.0f,
		0.0f,
		static_cast<float>(pool.poolRes),
		static_cast<float>(pool.poolRes),
		0.0f,
		1.0f
	};
	ctx->RSSetViewports(1, &vp);

	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(bakeVS, nullptr, 0);
	ctx->PSSetShader(bakePS, nullptr, 0);

	ID3D11Buffer* bakeCB[1]{ rvtBakeCB_->CB() };
	ctx->VSSetConstantBuffers(0, 1, bakeCB);
	ctx->PSSetConstantBuffers(0, 1, bakeCB);

	ID3D11SamplerState* bakeSamplers[2]{ anisoWrapSampler_.get(), linearClampSampler_.get() };
	ctx->PSSetSamplers(0, 2, bakeSamplers);

	ID3D11ShaderResourceView* atlasSRVs[3]{
		srvSplatWeights_.get(),
		srvVertexColor_.get(),
		srvWorldNormal_.get()
	};
	ctx->PSSetShaderResources(12, 3, atlasSRVs);

	const float gutter = static_cast<float>(pool.gutterTexels);
	const float resF = static_cast<float>(pool.poolRes);
	const float innerResF = std::max(1.0f, resF - 2.0f * gutter);
	const float gutterWorld = pool.tileWorldSize * (gutter / innerResF);

	const float tileWorldMinX = pool.worldOriginX + static_cast<float>(tileX) * pool.tileWorldSize;
	const float tileWorldMinY = pool.worldOriginY + static_cast<float>(tileY) * pool.tileWorldSize;
	const float sliceWorldMinX = tileWorldMinX - gutterWorld;
	const float sliceWorldMinY = tileWorldMinY - gutterWorld;
	const float sliceWorldSpan = pool.tileWorldSize + 2.0f * gutterWorld;
	const float sliceWorldMaxX = sliceWorldMinX + sliceWorldSpan;
	const float sliceWorldMaxY = sliceWorldMinY + sliceWorldSpan;
	const float invSliceSpan = 1.0f / std::max(1.0f, sliceWorldSpan);

	const float atlasWorldMinX = atlasMeta_.WorldOriginX();
	const float atlasWorldMinY = atlasMeta_.WorldOriginY();
	const float atlasInvExtentX = 1.0f / std::max(1.0f, atlasMeta_.WorldExtentX());
	const float atlasInvExtentY = 1.0f / std::max(1.0f, atlasMeta_.WorldExtentY());

	const float quadWorldSize = kCellSize * 0.5f; // 2048 world units per landscape quadrant
	const std::uint32_t quadsPerTile = pool.cellsPerTile * 2u;
	const std::int32_t qStartX = static_cast<std::int32_t>(tileX * quadsPerTile) - 1;
	const std::int32_t qEndX = static_cast<std::int32_t>((tileX + 1u) * quadsPerTile);
	const std::int32_t qStartY = static_cast<std::int32_t>(tileY * quadsPerTile) - 1;
	const std::int32_t qEndY = static_cast<std::int32_t>((tileY + 1u) * quadsPerTile);

	const float invSplatW = 1.0f / static_cast<float>(std::max(1u, atlasMeta_.splatWidth));
	const float invSplatH = 1.0f / static_cast<float>(std::max(1u, atlasMeta_.splatHeight));
	const float invQuadWorldSize = 1.0f / quadWorldSize;

	bool anyPending = false;

	for (std::int32_t qy = qStartY; qy <= qEndY; ++qy) {
		const float qMinY = atlasWorldMinY + static_cast<float>(qy) * quadWorldSize;
		const float qMaxY = qMinY + quadWorldSize;
		const float clipMinY = std::max(qMinY, sliceWorldMinY);
		const float clipMaxY = std::min(qMaxY, sliceWorldMaxY);
		if (clipMaxY <= clipMinY + 0.01f) {
			continue;
		}
		const std::uint32_t cqy = static_cast<std::uint32_t>(
			std::clamp<std::int32_t>(qy, 0, static_cast<std::int32_t>(atlasMeta_.quadsY) - 1));

		for (std::int32_t qx = qStartX; qx <= qEndX; ++qx) {
			const float qMinX = atlasWorldMinX + static_cast<float>(qx) * quadWorldSize;
			const float qMaxX = qMinX + quadWorldSize;
			const float clipMinX = std::max(qMinX, sliceWorldMinX);
			const float clipMaxX = std::min(qMaxX, sliceWorldMaxX);
			if (clipMaxX <= clipMinX + 0.01f) {
				continue;
			}
			const std::uint32_t cqx = static_cast<std::uint32_t>(
				std::clamp<std::int32_t>(qx, 0, static_cast<std::int32_t>(atlasMeta_.quadsX) - 1));

			const TerrainQuadPalette& pal = atlasMeta_.quadPalettes[static_cast<std::size_t>(cqy) * atlasMeta_.quadsX + cqx];

			ID3D11ShaderResourceView* layerSRVs[12]{};
			std::uint32_t layerFlags = 0u;
			float roughScale[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
			float roughOffset[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
			float specExp[4]{ 30.0f, 30.0f, 30.0f, 30.0f };

			for (std::uint32_t li = 0u; li < 4u; ++li) {
				const std::uint16_t matIdx = pal.layerIndices[li];
				ID3D11ShaderResourceView* diff = fallbackDiffuseSRV_.get();
				ID3D11ShaderResourceView* norm = fallbackFlatNormalSRV_.get();
				ID3D11ShaderResourceView* rmaos = fallbackRmaosSRV_.get();

				if (matIdx != kInvalidTerrainMaterial && matIdx < materials_.size()) {
					const ResidentMaterial& rm = materials_[matIdx];
					layerFlags |= (1u << li);
					if (rm.state == MaterialLoadState::Pending || rm.state == MaterialLoadState::Queued) {
						anyPending = true;
					}
					if (rm.diffuseSRV) {
						diff = rm.diffuseSRV.get();
					}
					if (rm.normalSRV) {
						norm = rm.normalSRV.get();
						layerFlags |= (1u << (8u + li));
					}
					if (rm.info.isTruePbr) {
						layerFlags |= (1u << (4u + li));
					}
					if (rm.rmaosSRV) {
						rmaos = rm.rmaosSRV.get();
						layerFlags |= (1u << (12u + li));
					}
					roughScale[li] = rm.info.roughnessScale;
					roughOffset[li] = rm.info.roughnessOffset;
					specExp[li] = rm.info.specularExponent;
				}
				layerSRVs[li] = diff;
				layerSRVs[4u + li] = norm;
				layerSRVs[8u + li] = rmaos;
			}
			// Ensure at least layer 0 is flagged valid if a quadrant palette was completely empty.
			if ((layerFlags & 0xFu) == 0u) {
				layerFlags |= 1u;
			}
			// Bit 16 enables Deliot & Heitz 2-tap stochastic tiling breakup during RVT page bake
			// (follows live Terrain Variation -> Apply to LOD Terrain setting, 0.00 ms per-frame cost).
			if (lastStochasticTilingEnabled_) {
				layerFlags |= (1u << 16u);
			}

			// Map clipped world rect -> RTV texture UV [0..1] -> D3D11 NDC (V=0 at NDC Y=+1, V=1 at NDC Y=-1)
			// so TerrainClipmap's South->North sliceUV matches rendered slice texels with zero Y-flip!
			const float u0 = (clipMinX - sliceWorldMinX) * invSliceSpan;
			const float u1 = (clipMaxX - sliceWorldMinX) * invSliceSpan;
			const float v0 = (clipMinY - sliceWorldMinY) * invSliceSpan;
			const float v1 = (clipMaxY - sliceWorldMinY) * invSliceSpan;

			TerrainRvtBakeCB cb{};
			cb.ndcMin[0] = u0 * 2.0f - 1.0f;
			cb.ndcMin[1] = 1.0f - v0 * 2.0f;
			cb.ndcMax[0] = u1 * 2.0f - 1.0f;
			cb.ndcMax[1] = 1.0f - v1 * 2.0f;
			cb.worldMin[0] = clipMinX;
			cb.worldMin[1] = clipMinY;
			cb.worldSize[0] = clipMaxX - clipMinX;
			cb.worldSize[1] = clipMaxY - clipMinY;
			cb.atlasWorldMin[0] = atlasWorldMinX;
			cb.atlasWorldMin[1] = atlasWorldMinY;
			cb.atlasInvWorldSize[0] = atlasInvExtentX;
			cb.atlasInvWorldSize[1] = atlasInvExtentY;
			cb.atlasTexSize[0] = static_cast<float>(atlasMeta_.width);
			cb.atlasTexSize[1] = static_cast<float>(atlasMeta_.height);
			cb.atlasInvTexSize[0] = 1.0f / static_cast<float>(std::max(1u, atlasMeta_.width));
			cb.atlasInvTexSize[1] = 1.0f / static_cast<float>(std::max(1u, atlasMeta_.height));

			// Unshared 9x9 per-quadrant splat layout: quadrant (cqx, cqy) owns exact texels
			// [cqx*9 .. cqx*9+8] x [cqy*9 .. cqy*9+8] covering [quadMinX..quadMaxX] x [quadMinY..quadMaxY].
			// Map the clipped gutter rect linearly into exact texel-center UVs so edges & gutters
			// interpolate all the way to all 4 boundaries with zero shared-border bleed!
			static_assert(WorldTerrainAtlas::kSplatSamplesPerQuad == 9u, "Expected 9x9 unshared per-quadrant splat layout");
			constexpr float kSplatStep = static_cast<float>(WorldTerrainAtlas::kSplatSamplesPerQuad);
			constexpr float kSplatMaxCenter = kSplatStep - 0.5f;

			const float quadMinX = atlasWorldMinX + static_cast<float>(cqx) * quadWorldSize;
			const float quadMinY = atlasWorldMinY + static_cast<float>(cqy) * quadWorldSize;
			const float qSplatU0 = (static_cast<float>(cqx) * kSplatStep + 0.5f) * invSplatW;
			const float qSplatU1 = (static_cast<float>(cqx) * kSplatStep + kSplatMaxCenter) * invSplatW;
			const float qSplatV0 = (static_cast<float>(cqy) * kSplatStep + 0.5f) * invSplatH;
			const float qSplatV1 = (static_cast<float>(cqy) * kSplatStep + kSplatMaxCenter) * invSplatH;

			const float tX0 = std::clamp((clipMinX - quadMinX) * invQuadWorldSize, 0.0f, 1.0f);
			const float tX1 = std::clamp((clipMaxX - quadMinX) * invQuadWorldSize, 0.0f, 1.0f);
			const float tY0 = std::clamp((clipMinY - quadMinY) * invQuadWorldSize, 0.0f, 1.0f);
			const float tY1 = std::clamp((clipMaxY - quadMinY) * invQuadWorldSize, 0.0f, 1.0f);

			cb.splatUvMin[0] = std::lerp(qSplatU0, qSplatU1, tX0);
			cb.splatUvMin[1] = std::lerp(qSplatV0, qSplatV1, tY0);
			cb.splatUvMax[0] = std::lerp(qSplatU0, qSplatU1, tX1);
			cb.splatUvMax[1] = std::lerp(qSplatV0, qSplatV1, tY1);
			cb.splatTexSize[0] = static_cast<float>(atlasMeta_.splatWidth);
			cb.splatTexSize[1] = static_cast<float>(atlasMeta_.splatHeight);
			cb.splatInvTexSize[0] = invSplatW;
			cb.splatInvTexSize[1] = invSplatH;
			cb.uvScalePerWorldUnit = config_.textureRepeatsPerCell * kInvCellSize;
			cb.detailNormalStrength = config_.detailNormalStrength;
			cb.macroNoiseStrength = config_.macroNoiseStrength;
			cb.layerFlagsMask = layerFlags;
			for (std::uint32_t li = 0u; li < 4u; ++li) {
				cb.layerRoughnessScale[li] = roughScale[li];
				cb.layerRoughnessOffset[li] = roughOffset[li];
				cb.layerSpecExponent[li] = specExp[li];
			}

			rvtBakeCB_->Update(cb);
			ctx->PSSetShaderResources(0, 12, layerSRVs);
			ctx->Draw(6u, 0u);
		}
	}

	// Unbind RTVs & bake SRVs, then generate hardware mipmaps for ONLY this physical slice!
	ID3D11RenderTargetView* nullRtvs[2]{ nullptr, nullptr };
	ctx->OMSetRenderTargets(2, nullRtvs, nullptr);
	ctx->PSSetShaderResources(0, 15, nullPs15);

	if (slice.albedoSliceSRV) {
		ctx->GenerateMips(slice.albedoSliceSRV.get());
	}
	if (slice.normalRoughSliceSRV) {
		ctx->GenerateMips(slice.normalRoughSliceSRV.get());
	}

	outIsProvisional = anyPending;
	return true;
}

void GpuTerrainManager::GatherRvtCandidates(
	RvtPool& pool,
	const Vec3& cameraPos,
	std::int32_t& outCamTileX,
	std::int32_t& outCamTileY,
	std::vector<RvtTileCandidate>& outCandidates)
{
	outCandidates.clear();
	outCamTileX = 0;
	outCamTileY = 0;
	if (!pool.IsReadyForSampling() || pool.tileWorldSize < 1.0f) {
		return;
	}

	outCamTileX = static_cast<std::int32_t>(std::floor((cameraPos.x - pool.worldOriginX) / pool.tileWorldSize));
	outCamTileY = static_cast<std::int32_t>(std::floor((cameraPos.y - pool.worldOriginY) / pool.tileWorldSize));

	// Max radius in tiles that our physical page pool can comfortably hold (~sqrt(pages / pi) + 1).
	const std::int32_t maxRadiusTiles = std::max<std::int32_t>(
		2,
		static_cast<std::int32_t>(std::ceil(std::sqrt(static_cast<double>(pool.poolCount) / 3.14159265))) + 1);

	const std::int32_t minTx = std::max<std::int32_t>(0, outCamTileX - maxRadiusTiles);
	const std::int32_t maxTx = std::min<std::int32_t>(static_cast<std::int32_t>(pool.gridWidth) - 1, outCamTileX + maxRadiusTiles);
	const std::int32_t minTy = std::max<std::int32_t>(0, outCamTileY - maxRadiusTiles);
	const std::int32_t maxTy = std::min<std::int32_t>(static_cast<std::int32_t>(pool.gridHeight) - 1, outCamTileY + maxRadiusTiles);

	const std::int64_t maxDistSq = static_cast<std::int64_t>(maxRadiusTiles) * maxRadiusTiles;
	for (std::int32_t ty = minTy; ty <= maxTy; ++ty) {
		for (std::int32_t tx = minTx; tx <= maxTx; ++tx) {
			const std::int64_t dx = static_cast<std::int64_t>(tx) - outCamTileX;
			const std::int64_t dy = static_cast<std::int64_t>(ty) - outCamTileY;
			const std::int64_t d2 = dx * dx + dy * dy;
			if (d2 > maxDistSq) {
				continue;
			}
			const std::uint32_t utx = static_cast<std::uint32_t>(tx);
			const std::uint32_t uty = static_cast<std::uint32_t>(ty);
			if (!TileHasValidLand(pool, utx, uty)) {
				continue;
			}

			const std::size_t idx = static_cast<std::size_t>(uty) * pool.gridWidth + utx;
			RvtTileState& ts = pool.tiles[idx];
			if (ts.physicalSlice != kRvtInvalidSlice) {
				// Touch LRU timestamp so nearby resident tiles are never evicted.
				pool.slices[ts.physicalSlice].lastUsedFrame = rvtTickFrame_;
				if (ts.needsUpgrade) {
					outCandidates.push_back({ utx, uty, d2, true });
				}
			} else {
				if (ts.firstWantedFrame == 0u) {
					ts.firstWantedFrame = rvtTickFrame_;
				}
				outCandidates.push_back({ utx, uty, d2, false });
			}
		}
	}

	std::sort(outCandidates.begin(), outCandidates.end(), [](const RvtTileCandidate& a, const RvtTileCandidate& b) {
		if (a.distSq != b.distSq) return a.distSq < b.distSq;
		if (a.isUpgrade != b.isUpgrade) return !a.isUpgrade; // Prioritize unbaked tiles over upgrades at equal distance
		return (a.ty != b.ty) ? (a.ty < b.ty) : (a.tx < b.tx);
	});
}

void GpuTerrainManager::BakeRvtCandidates(
	ID3D11DeviceContext* ctx,
	RvtPool& pool,
	std::int32_t camTileX,
	std::int32_t camTileY,
	const std::vector<RvtTileCandidate>& candidates,
	std::uint32_t& ioRemainingBudget)
{
	if (!ctx || !pool.IsReadyForSampling() || candidates.empty() || ioRemainingBudget == 0u) {
		return;
	}

	bool indirectionDirty = false;
	for (const RvtTileCandidate& cand : candidates) {
		if (ioRemainingBudget == 0u) {
			break;
		}
		const std::size_t idx = static_cast<std::size_t>(cand.ty) * pool.gridWidth + cand.tx;
		RvtTileState& ts = pool.tiles[idx];

		const bool matsReady = AreTileMaterialsReady(pool, cand.tx, cand.ty);
		if (!matsReady) {
			// Skip unready tiles while lower tier / VCLR fallback displays cleanly; only fall back
			// to a provisional bake if a tile has waited > kProvisionalWaitFrames without finishing.
			if (cand.isUpgrade || (rvtTickFrame_ - ts.firstWantedFrame) < kProvisionalWaitFrames) {
				continue;
			}
		}

		bool evicted = false;
		std::int32_t oldTileX = -1;
		std::int32_t oldTileY = -1;
		const std::uint16_t sliceIdx = SelectOrEvictRvtSlice(
			pool, cand.tx, cand.ty, camTileX, camTileY, evicted, oldTileX, oldTileY);
		if (sliceIdx == kRvtInvalidSlice) {
			continue;
		}

		bool isProvisional = false;
		if (!BakeRvtSlice(ctx, pool, cand.tx, cand.ty, sliceIdx, isProvisional)) {
			continue;
		}

		// Commit eviction & new virtual->physical mapping atomically ONLY after GPU bake succeeds.
		if (evicted && oldTileX >= 0 && oldTileY >= 0 &&
			static_cast<std::uint32_t>(oldTileX) < pool.gridWidth &&
			static_cast<std::uint32_t>(oldTileY) < pool.gridHeight) {
			const std::size_t oldIdx =
				static_cast<std::size_t>(oldTileY) * pool.gridWidth + static_cast<std::uint32_t>(oldTileX);
			pool.tiles[oldIdx].physicalSlice = kRvtInvalidSlice;
			pool.tiles[oldIdx].needsUpgrade = false;
			pool.indirectionCPU[oldIdx] = kRvtInvalidSlice;
			++pool.evictions;
			indirectionDirty = true;
		}

		RvtPhysicalSlice& sl = pool.slices[sliceIdx];
		sl.ownerTileX = static_cast<std::int32_t>(cand.tx);
		sl.ownerTileY = static_cast<std::int32_t>(cand.ty);
		sl.lastUsedFrame = rvtTickFrame_;
		sl.provisional = isProvisional;

		if (ts.physicalSlice != sliceIdx) {
			ts.physicalSlice = sliceIdx;
			pool.indirectionCPU[idx] = sliceIdx;
			indirectionDirty = true;
		}
		ts.needsUpgrade = false;
		--ioRemainingBudget;
	}

	if (indirectionDirty) {
		UploadRvtIndirectionTexture(ctx, pool);
	}
}

void GpuTerrainManager::Tick(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	const Vec3& cameraPos,
	std::uint32_t maxPagesPerFrame,
	const FrustumPlanes* frustum)
{
	if (!initialized_ || !device || !ctx) {
		return;
	}

	++rvtTickFrame_;

	// 1. Check if background WorldTerrainAtlas build finished and upload GPU atlas textures.
	{
		std::optional<ReadyAtlasPayload> payload;
		{
			std::scoped_lock lk(readyAtlasMutex_);
			if (readyAtlas_) {
				payload = std::move(readyAtlas_);
				readyAtlas_.reset();
			}
		}
		if (payload && payload->generation == generation_.load(std::memory_order_acquire)) {
			(void)UploadWorldspaceAtlas(device, ctx, std::move(payload->atlas), payload->fromCache);
		}
	}

	if (!atlasReady_.load(std::memory_order_acquire) || !farRvt_.IsReadyForSampling()) {
		return;
	}

	// Track live Terrain Variation -> Apply to LOD Terrain toggle; re-bake resident RVT tiles & Macro Atlas
	// in-place (nearest/frustum first, zero blank flash) whenever the user flips it.
	const bool curStochastic = streamlod::host::IsHostTerrainVariationLodEnabled();
	if (!hasStochasticTilingState_) {
		lastStochasticTilingEnabled_ = curStochastic;
		hasStochasticTilingState_ = true;
	} else if (curStochastic != lastStochasticTilingEnabled_) {
		lastStochasticTilingEnabled_ = curStochastic;
		const auto markPoolRebake = [](RvtPool& pool) {
			for (RvtTileState& ts : pool.tiles) {
				if (ts.physicalSlice != kRvtInvalidSlice) {
					ts.needsUpgrade = true;
				}
			}
		};
		markPoolRebake(nearRvt_);
		markPoolRebake(farRvt_);
		if (macroAtlas_.IsAllocated()) {
			for (MacroChunkState& st : macroAtlas_.chunks) {
				if (st.baked) {
					st.provisional = true;
					st.needsUpgrade = true;
				}
			}
			macroAtlas_.fullDetailChunkCount = 0u;
		}
	}

	// 2. Drain budgeted async LTEX DDS uploads onto GPU.
	DrainReadyMaterialUploads(device, config_.maxTexUploadsPerFrame);

	// 3. Gather candidate tiles around camera for BOTH Near RVT (1x1 cell) and Far RVT (2x2 cells).
	std::int32_t nearCamTx = 0;
	std::int32_t nearCamTy = 0;
	std::vector<RvtTileCandidate> nearCandidates;
	if (config_.enableNearRvt && nearRvt_.IsReadyForSampling()) {
		nearCandidates.reserve(64u);
		GatherRvtCandidates(nearRvt_, cameraPos, nearCamTx, nearCamTy, nearCandidates);
	}

	std::int32_t farCamTx = 0;
	std::int32_t farCamTy = 0;
	std::vector<RvtTileCandidate> farCandidates;
	farCandidates.reserve(64u);
	GatherRvtCandidates(farRvt_, cameraPos, farCamTx, farCamTy, farCandidates);

	// Prefetch LTEX DDS textures ahead of GPU baking: camera-adjacent tiles first, then remaining world LTEX
	// materials in bounded batches so the Tier 2 Global Macro Atlas gets 100% real biome textures continent-wide.
	const std::size_t nearPrefetch = std::min<std::size_t>(nearCandidates.size(), 32u);
	for (std::size_t i = 0; i < nearPrefetch; ++i) {
		EnqueueMaterialsForTile(nearRvt_, nearCandidates[i].tx, nearCandidates[i].ty);
	}
	const std::size_t farPrefetch = std::min<std::size_t>(farCandidates.size(), 24u);
	for (std::size_t i = 0; i < farPrefetch; ++i) {
		EnqueueMaterialsForTile(farRvt_, farCandidates[i].tx, farCandidates[i].ty);
	}
	if (macroAtlas_.IsAllocated()) {
		EnqueueRemainingWorldMaterials(16u);
	}

	// 4. Budgeted GPU RVT page baking: prioritize Near RVT, then Far RVT.
	const std::uint32_t totalBudget = (maxPagesPerFrame > 0u)
		? std::clamp(maxPagesPerFrame, 1u, 16u)
		: config_.maxPagesBakedPerFrame;
	std::uint32_t remainingBudget = totalBudget;

	if (!nearCandidates.empty() && remainingBudget > 0u) {
		BakeRvtCandidates(ctx, nearRvt_, nearCamTx, nearCamTy, nearCandidates, remainingBudget);
	}
	if (!farCandidates.empty() && remainingBudget > 0u) {
		BakeRvtCandidates(ctx, farRvt_, farCamTx, farCamTy, farCandidates, remainingBudget);
	}

	// 5. Tier 2 Global Worldspace Macro Atlas: frustum-first progressive bake (~1-2s on load, then 0.00 ms forever!).
	if (macroAtlas_.IsAllocated()) {
		const std::uint32_t macroBudget = config_.maxMacroChunksPerFrame + ((remainingBudget == totalBudget) ? 4u : 0u);
		TickMacroAtlas(ctx, cameraPos, frustum, macroBudget);
	}
}

void GpuTerrainManager::Render(ID3D11DeviceContext* ctx, const TerrainRenderInput& input)
{
	if (!initialized_ || !ctx || !atlasReady_.load(std::memory_order_acquire)) {
		return;
	}
	if (!input.renderParamsCB || !input.cellFadeCB || !srvHeightmap_ || !srvWorldNormal_ || !srvVertexColor_) {
		return;
	}

	const bool isDepthPrepass = (input.passKind == TerrainPassKind::DepthPrepass);
	const bool isDeferredColor = (input.passKind == TerrainPassKind::DeferredColor);
	const bool isPrimaryView = isDepthPrepass || isDeferredColor;

	ID3D11VertexShader* vs = GetClipmapVS();
	ID3D11PixelShader* ps = isDepthPrepass
		? GetClipmapDepthPS(input.reverseZ)
		: GetClipmapPS(isDeferredColor, input.reverseZ);
	if (!vs || !ps) {
		return;
	}

	ID3D11Buffer* perFrame = input.perFrameCB
		? input.perFrameCB
		: (globals::game::perFrame.get() ? *globals::game::perFrame.get() : nullptr);
	if (!perFrame) {
		return;
	}

	streamlod::host::ScopedD3D11StateGuard stateGuard(ctx);

	if (input.bindTargets && globals::game::renderer) {
		const auto [screenW, screenH] = globals::game::renderer->GetScreenSize();
		if (isDepthPrepass) {
			if (!streamlod::host::BindMainDepthOnlyTarget(ctx)) {
				return;
			}
		} else if (isDeferredColor) {
			streamlod::host::BindDeferredGBufferTargets(ctx);
		}
		if (isPrimaryView) {
			const float2 renderSize = Util::ConvertToDynamic({ static_cast<float>(screenW), static_cast<float>(screenH) });
			D3D11_VIEWPORT vp{ 0.0f, 0.0f, std::max(1.0f, renderSize.x), std::max(1.0f, renderSize.y), 0.0f, 1.0f };
			ctx->RSSetViewports(1, &vp);
		}
	}

	const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	const bool manualReverseDS = input.reverseZ && !streamlod::host::HostAutoFlipsDepthStencilState();
	ctx->OMSetBlendState(blendStateOpaque_.get(), blendFactor, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(manualReverseDS ? dsStateReverseZ_.get() : dsStateStandardZ_.get(), 0u);
	ctx->RSSetState(rsStateSolid_.get());

	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	ID3D11Buffer* vsCBs012[3]{ input.renderParamsCB, terrainParamsCB_->CB(), input.cellFadeCB };
	ID3D11Buffer* sharedCB[1]{ globals::state->sharedDataCB->CB() };
	ID3D11Buffer* perFrameCB[1]{ perFrame };
	ID3D11Buffer* hostPSCBs[3]{
		globals::state->permutationCB->CB(),
		globals::state->sharedDataCB->CB(),
		globals::state->featureDataCB->CB()
	};

	ID3D11ShaderResourceView* vsSRVs[3]{
		srvHeightmap_.get(),
		srvWorldNormal_.get(),
		srvVertexColor_.get()
	};
	ID3D11ShaderResourceView* psSRVs[11]{
		srvHeightmap_.get(),
		srvWorldNormal_.get(),
		srvVertexColor_.get(),
		farRvt_.indirectionSRV.get(),
		farRvt_.albedoSRV.get(),
		farRvt_.normalRoughSRV.get(),
		nearRvt_.indirectionSRV.get(),
		nearRvt_.albedoSRV.get(),
		nearRvt_.normalRoughSRV.get(),
		macroAtlas_.albedoSRV.get(),
		macroAtlas_.normalRoughSRV.get()
	};
	ID3D11SamplerState* linearSamp[1]{ linearClampSampler_.get() };

	ctx->GSSetShader(nullptr, nullptr, 0);
	ctx->HSSetShader(nullptr, nullptr, 0);
	ctx->DSSetShader(nullptr, nullptr, 0);

	ctx->VSSetShader(vs, nullptr, 0);
	ctx->VSSetConstantBuffers(0, 3, vsCBs012);
	ctx->VSSetConstantBuffers(5, 1, sharedCB);
	ctx->VSSetConstantBuffers(12, 1, perFrameCB);
	ctx->VSSetShaderResources(0, 3, vsSRVs);
	ctx->VSSetSamplers(0, 1, linearSamp);

	ctx->PSSetShader(ps, nullptr, 0);
	ctx->PSSetConstantBuffers(0, 3, vsCBs012);
	if (!isDepthPrepass) {
		ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
		ctx->PSSetConstantBuffers(12, 1, perFrameCB);
		ctx->PSSetShaderResources(0, 11, psSRVs);
	} else {
		ctx->PSSetShaderResources(0, 3, vsSRVs);
	}
	ctx->PSSetSamplers(0, 1, linearSamp);

	const bool oceanHeightValid = IsWaterHeightValid(atlasMeta_);
	const bool hasOcean = oceanHeightValid && (atlasMeta_.defaultLandHeight < atlasMeta_.defaultWaterHeight - 32.0f);
	const bool waterValid = input.enableDistantWater && oceanHeightValid;
	const bool rvtActive = input.enableRvt && farRvt_.IsReadyForSampling();
	const bool nearRvtActive = input.enableRvt && input.enableNearRvt && config_.enableNearRvt && nearRvt_.IsReadyForSampling();
	const bool macroAtlasActive = input.enableRvt && macroAtlas_.IsReadyForSampling();
	const std::uint32_t baseFlags =
		(input.enableActiveCellCutout ? TerrainShaderFlags::ActiveCellCutout : 0u) |
		(rvtActive ? TerrainShaderFlags::EnableRvt : 0u) |
		(waterValid ? TerrainShaderFlags::EnableDistantWater : 0u) |
		(nearRvtActive ? TerrainShaderFlags::EnableNearRvt : 0u) |
		(hasOcean ? TerrainShaderFlags::HasOcean : 0u) |
		(macroAtlasActive ? TerrainShaderFlags::EnableMacroAtlas : 0u);

	const float farGutter = static_cast<float>(farRvt_.gutterTexels);
	const float farResF = static_cast<float>(std::max(1u, farRvt_.poolRes));
	const float farInnerUvScale = (farResF - 2.0f * farGutter) / farResF;
	const float farInnerUvBias = farGutter / farResF;
	const double farMaxRadiusWorld =
		std::sqrt(static_cast<double>(farRvt_.poolCount) / 3.14159265) * static_cast<double>(farRvt_.tileWorldSize);
	const float farFadeEnd = static_cast<float>(farMaxRadiusWorld * 0.90);
	const float farFadeStart = std::max(8192.0f, farFadeEnd - farRvt_.tileWorldSize * 1.5f);
	const float farInvFadeWidth = (farFadeEnd > farFadeStart + 1.0f) ? (1.0f / (farFadeEnd - farFadeStart)) : 0.0f;

	float nearInnerUvScale = 1.0f;
	float nearInnerUvBias = 0.0f;
	float nearFadeStart = 16384.0f;
	float nearInvFadeWidth = 0.0f;
	if (nearRvtActive) {
		const float nearGutter = static_cast<float>(nearRvt_.gutterTexels);
		const float nearResF = static_cast<float>(std::max(1u, nearRvt_.poolRes));
		nearInnerUvScale = (nearResF - 2.0f * nearGutter) / nearResF;
		nearInnerUvBias = nearGutter / nearResF;
		const double nearMaxRadiusTiles =
			std::max(1.0, std::sqrt(static_cast<double>(nearRvt_.poolCount) / 3.14159265) - 0.85);
		const float nearFadeEnd = std::max(
			4096.0f,
			static_cast<float>(nearMaxRadiusTiles * static_cast<double>(nearRvt_.tileWorldSize)));
		nearFadeStart = std::max(2048.0f, nearFadeEnd - nearRvt_.tileWorldSize * 1.5f);
		nearInvFadeWidth = (nearFadeEnd > nearFadeStart + 1.0f) ? (1.0f / (nearFadeEnd - nearFadeStart)) : 0.0f;
	}

	const std::uint32_t N = builtGridSize_;
	const float halfN = static_cast<float>(N) * 0.5f;
	const float quarterN = static_cast<float>(N) * 0.25f;
	const float atlasMinX = atlasMeta_.WorldOriginX();
	const float atlasMinY = atlasMeta_.WorldOriginY();
	const float atlasMaxX = atlasMinX + atlasMeta_.WorldExtentX();
	const float atlasMaxY = atlasMinY + atlasMeta_.WorldExtentY();

	TerrainParamsCB cb{};
	cb.gridSize = N;
	cb.halfGridSize = halfN;
	cb.atlasWorldMin[0] = atlasMinX;
	cb.atlasWorldMin[1] = atlasMinY;
	cb.atlasInvWorldSize[0] = 1.0f / std::max(1.0f, atlasMeta_.WorldExtentX());
	cb.atlasInvWorldSize[1] = 1.0f / std::max(1.0f, atlasMeta_.WorldExtentY());
	cb.atlasTexSize[0] = static_cast<float>(atlasMeta_.width);
	cb.atlasTexSize[1] = static_cast<float>(atlasMeta_.height);
	cb.atlasInvTexSize[0] = 1.0f / static_cast<float>(std::max(1u, atlasMeta_.width));
	cb.atlasInvTexSize[1] = 1.0f / static_cast<float>(std::max(1u, atlasMeta_.height));
	cb.minHeight = atlasMeta_.minHeight;
	cb.heightRange = std::max(1.0f, atlasMeta_.maxHeight - atlasMeta_.minHeight);
	cb.defaultLandHeight = atlasMeta_.defaultLandHeight;
	cb.defaultWaterHeight = atlasMeta_.defaultWaterHeight;
	cb.activeMaskLo = input.activeCells.MaskLo();
	cb.activeMaskHi = input.activeCells.MaskHi();
	cb.activeCellMargin = config_.activeCellMargin;
	cb.rvtWorldOrigin[0] = farRvt_.worldOriginX;
	cb.rvtWorldOrigin[1] = farRvt_.worldOriginY;
	cb.rvtInvTileWorldSize = 1.0f / std::max(1.0f, farRvt_.tileWorldSize);
	cb.rvtUvPerWorldUnit = farInnerUvScale / std::max(1.0f, farRvt_.tileWorldSize);
	cb.rvtGridWidth = farRvt_.gridWidth;
	cb.rvtGridHeight = farRvt_.gridHeight;
	cb.rvtInnerUvScale = farInnerUvScale;
	cb.rvtInnerUvBias = farInnerUvBias;
	cb.rvtFadeStart = farFadeStart;
	cb.rvtInvFadeWidth = farInvFadeWidth;
	cb.macroNoiseStrength = config_.macroNoiseStrength;
	cb.activeCellSkirtDepress = config_.activeCellSkirtDepress;
	cb.maxRenderDistance = input.maxRenderDistance;
	cb.microDetailStrength = config_.microDetailStrength;
	cb.heightmapMaxMip = heightmapMaxMip_;
	cb.nearRvtWorldOrigin[0] = nearRvt_.worldOriginX;
	cb.nearRvtWorldOrigin[1] = nearRvt_.worldOriginY;
	cb.nearRvtInvTileWorldSize = 1.0f / std::max(1.0f, nearRvt_.tileWorldSize);
	cb.nearRvtUvPerWorldUnit = nearInnerUvScale / std::max(1.0f, nearRvt_.tileWorldSize);
	cb.nearRvtGridWidth = nearRvtActive ? nearRvt_.gridWidth : 0u;
	cb.nearRvtGridHeight = nearRvtActive ? nearRvt_.gridHeight : 0u;
	cb.nearRvtInnerUvScale = nearInnerUvScale;
	cb.nearRvtInnerUvBias = nearInnerUvBias;
	cb.nearRvtFadeStart = nearFadeStart;
	cb.nearRvtInvFadeWidth = nearInvFadeWidth;

	// Precompute snapped ring origins & parity offsets (dx, dy in {0, 1}) across all levels.
	struct RingDraw
	{
		float originX = 0.0f;
		float originY = 0.0f;
		float spacing = 128.0f;
		std::uint32_t level = 0u;
		const ClipmapRingMesh* mesh = nullptr;
	};
	std::array<RingDraw, 8> rings{};
	std::uint32_t ringCount = 0u;

	std::int64_t prevKx = 0;
	std::int64_t prevKy = 0;
	for (std::uint32_t level = 0u; level < config_.numLevels; ++level) {
		const float spacing = config_.baseGridSpacing * static_cast<float>(1u << level);
		const float snapStep = 2.0f * spacing;
		const std::int64_t kx = static_cast<std::int64_t>(std::floor(static_cast<double>(input.cameraPos.x) / snapStep));
		const std::int64_t ky = static_cast<std::int64_t>(std::floor(static_cast<double>(input.cameraPos.y) / snapStep));
		const float originX = static_cast<float>(kx) * snapStep;
		const float originY = static_cast<float>(ky) * snapStep;

		const ClipmapRingMesh* mesh = &fullGridMesh_;
		if (level > 0u) {
			const std::uint32_t dx = static_cast<std::uint32_t>(std::clamp<std::int64_t>(prevKx - 2 * kx, 0, 1));
			const std::uint32_t dy = static_cast<std::uint32_t>(std::clamp<std::int64_t>(prevKy - 2 * ky, 0, 1));
			const std::uint32_t variant = dy * 2u + dx;
			mesh = &hollowRingMeshes_[variant];
		}

		prevKx = kx;
		prevKy = ky;

		// Skip rings strictly beyond maxRenderDistance (inner hole edge > maxRenderDistance).
		if (level > 0u && input.maxRenderDistance > 1.0f && (quarterN * spacing) > (input.maxRenderDistance + 4096.0f)) {
			continue;
		}

		// Skip rings completely covered by fully attached (fade == 0) active 5x5 cells!
		if (input.enableActiveCellCutout) {
			const float pad = halfN * spacing + config_.activeCellMargin + spacing;
			if (IsBoxStrictlyInsideAttachedCells(input.activeCells, originX - pad, originY - pad, originX + pad, originY + pad)) {
				continue;
			}
		}

		if (mesh && mesh->indexBuf && mesh->totalIndexCount > 0u) {
			rings[ringCount++] = { originX, originY, spacing, level, mesh };
		}
	}

	std::uint32_t totalDrawCalls = 0u;
	std::uint32_t totalRingsDrawn = 0u;
	std::uint32_t totalSectorsDrawn = 0u;
	std::uint32_t totalSectorsCulled = 0u;

	auto drawRingPass = [&](bool waterPass) {
		cb.terrainFlags = baseFlags | (waterPass ? TerrainShaderFlags::WaterPass : 0u);
		for (std::uint32_t i = 0u; i < ringCount; ++i) {
			const RingDraw& r = rings[i];
			const float padXY = 2.0f * r.spacing;

			// Sector-level frustum + active-cell + world-bounds + distance culling with contiguous run coalescing.
			std::uint32_t visibleRunsStart[64]{};
			std::uint32_t visibleRunsCount[64]{};
			std::uint32_t numRuns = 0u;
			std::uint32_t runStart = 0u;
			std::uint32_t runCount = 0u;

			const auto flushRun = [&]() {
				if (runCount > 0u && numRuns < 64u) {
					visibleRunsStart[numRuns] = runStart;
					visibleRunsCount[numRuns] = runCount;
					++numRuns;
				}
				runStart = 0u;
				runCount = 0u;
			};

			for (const ClipmapSector& sec : r.mesh->sectors) {
				const float minX = r.originX + (static_cast<float>(sec.minQuadX) - halfN) * r.spacing;
				const float maxX = r.originX + (static_cast<float>(sec.maxQuadX) - halfN) * r.spacing;
				const float minY = r.originY + (static_cast<float>(sec.minQuadY) - halfN) * r.spacing;
				const float maxY = r.originY + (static_cast<float>(sec.maxQuadY) - halfN) * r.spacing;

				bool visible = true;

				// 1. Worldspace atlas bounds check
				if ((maxX + padXY) < atlasMinX || (minX - padXY) > atlasMaxX ||
					(maxY + padXY) < atlasMinY || (minY - padXY) > atlasMaxY) {
					visible = false;
				}

				// 2. Max render distance check
				if (visible && input.maxRenderDistance > 1.0f) {
					const float cx = std::clamp(input.cameraPos.x, minX, maxX);
					const float cy = std::clamp(input.cameraPos.y, minY, maxY);
					const float dx = cx - input.cameraPos.x;
					const float dy = cy - input.cameraPos.y;
					const float limit = input.maxRenderDistance + padXY;
					if ((dx * dx + dy * dy) > (limit * limit)) {
						visible = false;
					}
				}

				// 3. Strictly inside attached active 5x5 cells check
				if (visible && input.enableActiveCellCutout) {
					const float cutPad = config_.activeCellMargin + padXY;
					if (IsBoxStrictlyInsideAttachedCells(
							input.activeCells,
							minX - cutPad,
							minY - cutPad,
							maxX + cutPad,
							maxY + cutPad)) {
						visible = false;
					}
				}

				// 4. Camera 6-plane frustum check with tight tile height bounds
				if (visible && input.hasFrustum) {
					float minZ = atlasMeta_.defaultWaterHeight - 64.0f;
					float maxZ = atlasMeta_.defaultWaterHeight + 64.0f;
					if (!waterPass) {
						QueryWorldHeightBounds(minX - padXY, minY - padXY, maxX + padXY, maxY + padXY, minZ, maxZ);
					}
					const Aabb box{
						{ minX - padXY, minY - padXY, minZ },
						{ maxX + padXY, maxY + padXY, maxZ }
					};
					if (!input.frustum.IntersectsAabb(box)) {
						visible = false;
					}
				}

				if (visible) {
					if (!waterPass) ++totalSectorsDrawn;
					if (runCount == 0u) {
						runStart = sec.indexStart;
						runCount = sec.indexCount;
					} else if (sec.indexStart == (runStart + runCount)) {
						runCount += sec.indexCount;
					} else {
						flushRun();
						runStart = sec.indexStart;
						runCount = sec.indexCount;
					}
				} else {
					if (!waterPass) ++totalSectorsCulled;
					flushRun();
				}
			}
			flushRun();

			if (numRuns == 0u) {
				continue;
			}

			if (!waterPass) {
				++totalRingsDrawn;
			}

			cb.ringOrigin[0] = r.originX;
			cb.ringOrigin[1] = r.originY;
			cb.ringSpacing = r.spacing;
			cb.enableMorph = (r.level + 1u < config_.numLevels) ? 1.0f : 0.0f;
			// Exact CDLOD morph band strictly between inner hole (< 17/32 * halfN) and outer edge (> 30/32 * halfN).
			const float morphStart = (0.65625f * halfN) * r.spacing;
			const float morphEnd = (0.90625f * halfN) * r.spacing;
			cb.morphStart = morphStart;
			cb.invMorphRange = 1.0f / std::max(1.0f, morphEnd - morphStart);
			cb.ringLevel = r.level;
			terrainParamsCB_->Update(cb);

			ctx->IASetIndexBuffer(r.mesh->indexBuf.get(), DXGI_FORMAT_R32_UINT, 0u);
			for (std::uint32_t ri = 0u; ri < numRuns; ++ri) {
				ctx->DrawIndexed(visibleRunsCount[ri], visibleRunsStart[ri], 0);
				++totalDrawCalls;
			}
		}
	};

	// Pass 1: Frustum-culled high-density CDLOD terrain mesh.
	drawRingPass(false);

	// Pass 2 (optional): Distant ocean/water plane at defaultWaterHeight (hardware Z-tested against Pass 1!).
	if (waterValid) {
		drawRingPass(true);
	}

	// Cleanly unbind all SRV slots (t0..t10 including Macro Atlas) so downstream passes & next frame's
	// macro/RVT bakes never hit D3D11 RTV/SRV hazards.
	ID3D11ShaderResourceView* nullSRVs11[11]{};
	ctx->VSSetShaderResources(0, 3, nullSRVs11);
	ctx->PSSetShaderResources(0, 11, nullSRVs11);

	if (isPrimaryView) {
		lastRingsDrawn_ = totalRingsDrawn;
		lastDrawCalls_ = totalDrawCalls;
		lastSectorsDrawn_ = totalSectorsDrawn;
		lastSectorsCulled_ = totalSectorsCulled;
		lastWaterActive_ = waterValid;
	}
}

bool GpuTerrainManager::HasLandAtCell(std::int32_t cellX, std::int32_t cellY) const noexcept
{
	if (!atlasReady_.load(std::memory_order_acquire) || landCellMask_.empty()) {
		return false;
	}
	const std::uint32_t cxCount = atlasMeta_.CellsX();
	const std::uint32_t cyCount = atlasMeta_.CellsY();
	if (cellX < atlasMeta_.minCell.x || cellX > atlasMeta_.maxCell.x ||
		cellY < atlasMeta_.minCell.y || cellY > atlasMeta_.maxCell.y) {
		return false;
	}
	const std::uint32_t lx = static_cast<std::uint32_t>(cellX - atlasMeta_.minCell.x);
	const std::uint32_t ly = static_cast<std::uint32_t>(cellY - atlasMeta_.minCell.y);
	const std::size_t idx = static_cast<std::size_t>(ly) * cxCount + lx;
	return idx < landCellMask_.size() && landCellMask_[idx] != 0u;
}

float GpuTerrainManager::GetLandCoverageFraction(float minX, float minY, float maxX, float maxY) const noexcept
{
	if (!atlasReady_.load(std::memory_order_acquire) || landCellMask_.empty()) {
		return 0.0f;
	}
	if (maxX < minX) std::swap(minX, maxX);
	if (maxY < minY) std::swap(minY, maxY);

	constexpr float kInvCellSize = 1.0f / 4096.0f;
	const std::int32_t cMinX = static_cast<std::int32_t>(std::floor(minX * kInvCellSize));
	const std::int32_t cMaxX = static_cast<std::int32_t>(std::floor((maxX - 1.0f) * kInvCellSize));
	const std::int32_t cMinY = static_cast<std::int32_t>(std::floor(minY * kInvCellSize));
	const std::int32_t cMaxY = static_cast<std::int32_t>(std::floor((maxY - 1.0f) * kInvCellSize));

	const std::int32_t x0 = std::min(cMinX, cMaxX);
	const std::int32_t x1 = std::max(cMinX, cMaxX);
	const std::int32_t y0 = std::min(cMinY, cMaxY);
	const std::int32_t y1 = std::max(cMinY, cMaxY);

	// Fast reject when entirely outside atlas bounding box.
	if (x1 < atlasMeta_.minCell.x || x0 > atlasMeta_.maxCell.x ||
		y1 < atlasMeta_.minCell.y || y0 > atlasMeta_.maxCell.y) {
		return 0.0f;
	}

	const std::uint32_t totalCells = static_cast<std::uint32_t>(x1 - x0 + 1) * static_cast<std::uint32_t>(y1 - y0 + 1);
	if (totalCells == 0u) {
		return 0.0f;
	}

	// Clamp iteration to atlas bounds (outside cells count as uncovered!).
	const std::int32_t ox0 = std::max(x0, atlasMeta_.minCell.x);
	const std::int32_t ox1 = std::min(x1, atlasMeta_.maxCell.x);
	const std::int32_t oy0 = std::max(y0, atlasMeta_.minCell.y);
	const std::int32_t oy1 = std::min(y1, atlasMeta_.maxCell.y);
	const std::uint32_t cxCount = atlasMeta_.CellsX();

	std::uint32_t covered = 0u;
	for (std::int32_t cy = oy0; cy <= oy1; ++cy) {
		const std::size_t row = static_cast<std::size_t>(cy - atlasMeta_.minCell.y) * cxCount;
		for (std::int32_t cx = ox0; cx <= ox1; ++cx) {
			if (landCellMask_[row + static_cast<std::size_t>(cx - atlasMeta_.minCell.x)] != 0u) {
				++covered;
			}
		}
	}
	return static_cast<float>(covered) / static_cast<float>(totalCells);
}

TerrainStats GpuTerrainManager::GetStats() const
{
	TerrainStats st{};
	st.atlasReady = atlasReady_.load(std::memory_order_acquire);
	st.atlasBuilding = atlasBuilding_.load(std::memory_order_acquire);
	st.atlasFromCache = atlasFromCache_;
	st.atlasWidth = atlasMeta_.width;
	st.atlasHeight = atlasMeta_.height;
	st.atlasCellsX = atlasMeta_.CellsX();
	st.atlasCellsY = atlasMeta_.CellsY();
	st.materialCount = static_cast<std::uint32_t>(materials_.size());
	for (const ResidentMaterial& rm : materials_) {
		if (rm.state == MaterialLoadState::Ready) {
			++st.residentMaterials;
		} else if (rm.state == MaterialLoadState::Pending || rm.state == MaterialLoadState::Queued) {
			++st.pendingMaterials;
		}
	}
	st.uniqueTexturesResident = static_cast<std::uint32_t>(textureCache_.size());
	st.rvtGridWidth = farRvt_.gridWidth;
	st.rvtGridHeight = farRvt_.gridHeight;
	st.rvtPageCapacity = farRvt_.poolCount;
	for (const RvtPhysicalSlice& sl : farRvt_.slices) {
		if (sl.ownerTileX >= 0) {
			++st.rvtPagesBaked;
			if (!sl.provisional) {
				++st.rvtPagesFullDetail;
			}
		}
	}
	st.rvtEvictions = farRvt_.evictions;

	st.nearRvtGridWidth = nearRvt_.gridWidth;
	st.nearRvtGridHeight = nearRvt_.gridHeight;
	st.nearRvtPageCapacity = nearRvt_.poolCount;
	for (const RvtPhysicalSlice& sl : nearRvt_.slices) {
		if (sl.ownerTileX >= 0) {
			++st.nearRvtPagesBaked;
			if (!sl.provisional) {
				++st.nearRvtPagesFullDetail;
			}
		}
	}
	st.nearRvtEvictions = nearRvt_.evictions;

	st.macroAtlasResolution = macroAtlas_.resolution;
	st.macroChunksTotal = macroAtlas_.landChunkCount;
	st.macroChunksBaked = macroAtlas_.bakedChunkCount;
	st.macroChunksFullDetail = macroAtlas_.fullDetailChunkCount;
	st.clipmapGridSize = builtGridSize_;
	st.lastRingsDrawn = lastRingsDrawn_;
	st.lastDrawCalls = lastDrawCalls_;
	st.lastSectorsDrawn = lastSectorsDrawn_;
	st.lastSectorsCulled = lastSectorsCulled_;
	st.waterPlaneActive = lastWaterActive_;
	return st;
}

} // namespace streamlod::adapter
