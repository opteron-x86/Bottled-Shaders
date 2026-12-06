#pragma once

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "HostBridge.h"
#include "streamlod/BsaArchive.h"
#include "streamlod/FoliageAlpha.h"
#include "streamlod/NifLoader.h"
#include "streamlod/Types.h"

namespace streamlod::adapter
{
// ============================================================================
// Clean Self-Contained World & Per-Frame Input Contract (Milestone 7)
// ============================================================================

struct GrassSpeciesDesc
{
	FormId formId = kInvalidFormId;
	std::string modelPath;
	float density = 32.0f;
	float minSlopeDeg = 0.0f;
	float maxSlopeDeg = 45.0f;
	float widthScale = 1.0f;
	float heightScale = 1.0f;
	bool uniformScaling = true;
	bool fitToSlope = true;
	bool underwater = false;
};

// One entry per `WorldTerrainAtlas::materials[m]` mapping terrain LTEX -> weighted GRAS species.
struct GrassTerrainLayerLink
{
	bool isRoadOrExclusion = false; // true for roads, cobbles, ice, snowroads, dirtpaths, sheer rock
	std::array<std::uint16_t, 4> speciesIndices{ 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu };
	std::array<float, 4> speciesWeights{ 1.0f, 0.0f, 0.0f, 0.0f };
};

// World XY footprint of qualifying M3 static buildings/structures/bridges/walls (radius >= 96u).
struct GrassBuildingFootprint
{
	float minX = 0.0f;
	float minY = 0.0f;
	float maxX = 0.0f;
	float maxY = 0.0f;
};

// Optional NGIO `.cgid` cached grass blade fast-path per exterior cell.
struct CachedGrassBlade
{
	float posX = 0.0f;
	float posY = 0.0f;
	float posZ = 0.0f;
	float scale = 1.0f;
	float yawRad = 0.0f;
	float tintBrightness = 1.0f;
	float normalX = 0.0f;
	float normalY = 0.0f;
	float normalZ = 1.0f;
	std::uint16_t speciesIndex = 0u;
	std::uint16_t flags = 0u;
};

using CachedCellLoaderFn = std::function<bool(std::int32_t cellX, std::int32_t cellY, std::vector<CachedGrassBlade>& outBlades)>;

struct DistantGrassWorldInput
{
	std::vector<GrassSpeciesDesc> species;
	std::vector<GrassTerrainLayerLink> terrainLayers;
	std::vector<GrassBuildingFootprint> buildingFootprints;
	float atlasMinX = 0.0f;
	float atlasMinY = 0.0f;
	float atlasExtentX = 4096.0f;
	float atlasExtentY = 4096.0f;
	CachedCellLoaderFn cachedCellLoader; // optional: streams NGIO .cgid cells async when non-null
};

struct DistantGrassRenderInput
{
	ID3D11Buffer* renderParamsCB = nullptr;     // StreamLOD::RenderParamsCB (b0)
	ID3D11Buffer* cellFadeCB = nullptr;         // StreamLOD::CellFadeCB (b2)
	ID3D11Buffer* perFrameCBOverride = nullptr; // Optional b12 override

	// Terrain SRVs from GpuTerrainManager
	ID3D11ShaderResourceView* srvHeightmap = nullptr;
	ID3D11ShaderResourceView* srvWorldNormal = nullptr;
	ID3D11ShaderResourceView* srvVertexColor = nullptr;
	ID3D11ShaderResourceView* srvQuadPalettes = nullptr;
	ID3D11ShaderResourceView* srvSplatWeights = nullptr;
	ID3D11ShaderResourceView* srvMacroAlbedo = nullptr;

	// Terrain metadata
	float atlasMinX = 0.0f;
	float atlasMinY = 0.0f;
	float atlasExtentX = 4096.0f;
	float atlasExtentY = 4096.0f;
	std::uint32_t atlasWidth = 0u;
	std::uint32_t atlasHeight = 0u;
	std::uint32_t quadsX = 0u;
	std::uint32_t quadsY = 0u;
	std::uint32_t splatWidth = 0u;
	std::uint32_t splatHeight = 0u;
	float minHeight = -2048.0f;
	float maxHeight = 2048.0f;
	float defaultWaterHeight = -14000.0f;

	// Camera & tuning
	Vec3 cameraPos{};
	Vec3 cameraForward{ 0.0f, 1.0f, 0.0f };
	FrustumPlanes frustum{};
	ActiveCellGrid activeCells{};
	bool enableFrustumCull = true;
	bool enableActiveCellCull = true;
	bool reverseZ = false;
	bool preferCachedCgid = true;
	float minDistance = 2400.0f;
	float maxDistance = 18000.0f;
	float densityScale = 1.0f;
	float bladeHeightScale = 1.0f;
	float windStrength = 1.0f;
	float fadeWidth = 1200.0f;

	// Pass mode (true = Deferred 8-target GBuffer; false = Forward / Water Reflections)
	bool deferredPass = true;
};

struct DistantGrassStats
{
	std::uint32_t speciesTotal = 0u;
	std::uint32_t speciesResident = 0u;
	std::uint32_t cachedCellsResident = 0u;
	std::uint32_t cachedBladesResident = 0u;
	std::uint32_t buildingFootprintsRasterized = 0u;
	bool usedCachedMode = false;
	std::uint32_t lastDrawCalls = 0u;
	std::uint32_t lastEmittedBlades = 0u;
};

// ============================================================================
// GPU Structs (Byte-for-byte match with GenerateDistantGrass.cs.hlsl & DistantGrass.hlsl)
// ============================================================================

// Compact 32-byte per-clump GPU grass blade shared by procedural scatter & NGIO .cgid cache.
struct alignas(16) GpuGrassBlade
{
	float posX = 0.0f;
	float posY = 0.0f;
	float posZ = 0.0f;
	float yawRad = 0.0f;

	float scale = 1.0f;
	std::uint32_t packedNormalFade = 0xFF808080u; // byte0=nx, byte1=ny, byte2=brightness(128=1.0), byte3=fade(255=1.0)
	std::uint32_t speciesAndFlags = 0x00010000u;  // low16=speciesIndex, high16=flags (bit0=fitToSlope, bit1=fromCache)
	std::uint32_t packedSeedTint = 0xFFFFFFFFu;   // rgb8=VCLR/variation tint, a8=wind phase seed
};
static_assert(sizeof(GpuGrassBlade) == 32);
STATIC_ASSERT_ALIGNAS_16(GpuGrassBlade);

// Per-species GPU metadata (32 bytes).
struct alignas(16) GpuGrassSpeciesMeta
{
	float meshWidth = 48.0f;
	float meshHeight = 42.0f;
	float minSlopeCos = 1.0f;    // cos(minSlopeDeg): normal.z <= minSlopeCos
	float maxSlopeCos = 0.7071f; // cos(maxSlopeDeg): normal.z >= maxSlopeCos

	float densityWeight = 0.8f;
	std::uint32_t atlasSlice = 0u; // 0 = procedural green fallback, 1..127 = streamed species slice
	std::uint32_t flags = 0x3u;    // bit0=fitToSlope, bit1=uniformScaling, bit2=underwater, bit3=resident
	std::uint32_t packedMedianRgb = 0x59FFFFFFu; // rgb8=median vertex color (neutral white), a8=alphaCutoff*255 (~0.35 = 89)
};
static_assert(sizeof(GpuGrassSpeciesMeta) == 32);
STATIC_ASSERT_ALIGNAS_16(GpuGrassSpeciesMeta);

// Per-terrain-LTEX material lookup entry (32 bytes).
struct alignas(16) GpuGrassMaterialLutEntry
{
	std::uint32_t packedSpecies01 = 0xFFFFFFFFu; // low16=species[0], high16=species[1]
	std::uint32_t packedSpecies23 = 0xFFFFFFFFu; // low16=species[2], high16=species[3]
	std::uint32_t flags = 0u;                    // bit0=isRoadOrExclusion, bit1=hasValidSpecies
	std::uint32_t reserved = 0u;

	float speciesCdf[4]{ 2.0f, 2.0f, 2.0f, 2.0f };
};
static_assert(sizeof(GpuGrassMaterialLutEntry) == 32);
STATIC_ASSERT_ALIGNAS_16(GpuGrassMaterialLutEntry);

// Compute shader parameters (`cbuffer GrassGenParams : register(b0)` in GenerateDistantGrass.cs.hlsl).
struct alignas(16) GrassGenParamsCB
{
	float frustumPlanes[6][4]{};

	float cameraPos[4]{ 0.0f, 0.0f, 0.0f, 0.0f }; // xyz=cameraPos, w=cellSpacing
	std::int32_t gridBaseCoord[2]{ 0, 0 };
	std::uint32_t gridDim = 256u;
	std::uint32_t maxOutputBlades = 65536u;

	float atlasWorldMin[2]{ 0.0f, 0.0f };
	float atlasInvWorldSize[2]{ 1.0f / 4096.0f, 1.0f / 4096.0f };

	float atlasTexSize[2]{ 33.0f, 33.0f };
	float atlasInvTexSize[2]{ 1.0f / 33.0f, 1.0f / 33.0f };

	std::uint32_t quadsX = 2u;
	std::uint32_t quadsY = 2u;
	float splatInvTexSize[2]{ 1.0f / 18.0f, 1.0f / 18.0f };

	float minHeight = -2048.0f;
	float heightRange = 4096.0f;
	float defaultWaterHeight = -14000.0f;
	float densityScale = 1.0f;

	float minDistance = 2400.0f;
	float maxDistance = 18000.0f;
	float fadeWidth = 1200.0f;
	float bladeHeightScale = 1.0f;

	std::int32_t activeGridOrigin[2]{ 0, 0 };
	std::uint32_t activeGridLength = 0u;
	std::uint32_t genFlags = 0u;

	std::uint32_t activeMaskLo = 0u;
	std::uint32_t activeMaskHi = 0u;
	std::uint32_t speciesCount = 0u;
	std::uint32_t terrainLayerCount = 0u;

	std::int32_t cachedGridOrigin[2]{ 0, 0 };
	std::uint32_t cachedSlotStride = 1024u;
	std::uint32_t activeCachedSlotCount = 0u;

	std::uint32_t cachedCellMask[8]{}; // 16x16 = 256-bit mask of resident .cgid cells (uint4[2] in HLSL)
};
static_assert(sizeof(GrassGenParamsCB) == 288);
STATIC_ASSERT_ALIGNAS_16(GrassGenParamsCB);

// Draw pass parameters (`cbuffer DistantGrassDrawParams : register(b1)` in DistantGrass.hlsl).
struct alignas(16) DistantGrassDrawParamsCB
{
	float atlasWorldMin[2]{ 0.0f, 0.0f };
	float atlasInvWorldSize[2]{ 1.0f / 4096.0f, 1.0f / 4096.0f };

	float atlasTexSize[2]{ 33.0f, 33.0f };
	float atlasInvTexSize[2]{ 1.0f / 33.0f, 1.0f / 33.0f };

	float bladeHeightScale = 1.0f;
	float bladeWidthScale = 1.0f;
	float windStrength = 1.0f;
	float defaultAlphaCutoff = 0.35f;

	std::uint32_t speciesCount = 0u;
	std::uint32_t maxBlades = 65536u;
	std::uint32_t grassFlags = 0u; // bit0=hasMacroAlbedo, bit1=hasVertexColor, bit2=reverseZ
	std::uint32_t reserved = 0u;
};
static_assert(sizeof(DistantGrassDrawParamsCB) == 64);
STATIC_ASSERT_ALIGNAS_16(DistantGrassDrawParamsCB);

// ============================================================================
// Milestone 7 — Hybrid Distant Grass LOD GPU Pipeline Manager
// ----------------------------------------------------------------------------
// Combines zero-cache GPU procedural grass scatter (`GenerateDistantGrass.cs.hlsl`)
// with optional asynchronous NGIO `.cgid` cell streaming into a single unified
// `DrawInstancedIndirect` Deferred GBuffer pass (`DistantGrass.hlsl`, <= 0.50 ms).
// ============================================================================
class GpuDistantGrassManager
{
public:
	static constexpr std::uint32_t kAtlasResolution = 256u;
	static constexpr std::uint32_t kAtlasMipLevels = 9u;
	static constexpr std::uint32_t kMaxAtlasSlices = 160u;
	static constexpr std::uint32_t kMaxProceduralBlades = 65536u;
	static constexpr std::uint32_t kMaxRenderedBlades = 131072u;
	static constexpr std::uint32_t kMaxCachedCells = 128u;
	static constexpr std::uint32_t kMaxBladesPerCachedCell = 2048u;
	static constexpr std::uint32_t kMaxBuildingMaskDim = 2048u;

	~GpuDistantGrassManager();

	void SetupResources();
	void ClearShaderCache();
	void Release();

	bool BeginWorldspace(
		ID3D11Device* device,
		std::shared_ptr<const VirtualFileSystem> vfs,
		WorldspaceId worldspaceId,
		const DistantGrassWorldInput& input);

	// Drains budgeted async species NIF/DDS atlas uploads and optional NGIO `.cgid` cell uploads.
	bool Tick(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		std::uint32_t maxUploadsPerFrame = 4u);

	// Dispatches GPU procedural scatter (+ optional cached `.cgid` compaction) and renders all
	// surviving distant grass clumps in ONE `DrawInstancedIndirect` call.
	bool GenerateAndRender(
		ID3D11DeviceContext* ctx,
		const DistantGrassRenderInput& input);

	[[nodiscard]] bool IsInitialized() const noexcept { return initialized_; }
	[[nodiscard]] bool IsReady() const noexcept
	{
		return initialized_ && worldReady_ && renderedBladesBuf_ != nullptr &&
		       indirectArgsBuf_ != nullptr && atlasSRV_ != nullptr;
	}
	[[nodiscard]] DistantGrassStats GetStats() const noexcept;

private:
	struct SpeciesPrepareJob
	{
		std::uint64_t generation = 0u;
		std::uint32_t speciesIndex = 0u;
		std::string modelPath;
		float widthScale = 1.0f;
		float heightScale = 1.0f;
	};

	struct GrassBakeSubmeshCpu
	{
		std::vector<NifVertex> vertices;
		std::vector<std::uint32_t> indices;
		std::vector<std::uint8_t> diffuseDdsBytes;
		float uvScale[2]{ 1.0f, 1.0f };
		float uvOffset[2]{ 0.0f, 0.0f };
		float alphaCutoff = 0.35f;
		bool alphaTestEnabled = true;
		bool vertexColorsEnabled = false;
	};

	struct ReadySpeciesUpload
	{
		std::uint64_t generation = 0u;
		std::uint32_t speciesIndex = 0u;
		std::string modelKey;
		float meshWidth = 48.0f;
		float meshHeight = 42.0f;
		std::uint32_t packedMedianRgb = 0x52FFFFFFu;
		Aabb modelBounds{};
		std::vector<GrassBakeSubmeshCpu> bakeSubmeshes;
	};

	struct CachedCellLoadJob
	{
		std::uint64_t generation = 0u;
		CellCoord cell{};
	};

	struct ReadyCachedCellUpload
	{
		std::uint64_t generation = 0u;
		CellCoord cell{};
		bool hasData = false;
		std::vector<GpuGrassBlade> blades;
	};

	struct CachedCellSlot
	{
		CellCoord cell{};
		std::uint32_t bladeCount = 0u;
		std::uint64_t lastUsedFrame = 0u;
		bool occupied = false;
	};

	struct alignas(16) GpuActiveCachedSlot
	{
		std::uint32_t ringSlotIndex = 0u;
		std::uint32_t bladeCount = 0u;
		std::int32_t cellX = 0;
		std::int32_t cellY = 0;
	};
	static_assert(sizeof(GpuActiveCachedSlot) == 16);

	void StopWorker();
	void WorkerLoop(std::stop_token st);
	bool CreateStaticPipelineResources(ID3D11Device* device);
	bool CreateBakeResources(ID3D11Device* device);
	bool CreateProceduralBuffers(ID3D11Device* device);
	bool AllocateSpeciesAtlas(ID3D11Device* device, ID3D11DeviceContext* ctx, std::uint32_t sliceCapacity);
	bool BakeSpeciesNifToSlice(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		const ReadySpeciesUpload& job,
		std::uint32_t targetSlice);
	bool RasterizeBuildingMask(ID3D11Device* device, const DistantGrassWorldInput& input);
	bool EnsureCachedRingBuffer(ID3D11Device* device);
	void RequestCachedCellsAround(const Vec3& cameraPos, float maxDistance);
	std::uint32_t SelectOrEvictCachedSlot(const CellCoord& cell, const Vec3& cameraPos);
	void FlushSpeciesMetaBuffer(ID3D11DeviceContext* ctx);

	ID3D11ComputeShader* GetGenerateCS();
	ID3D11ComputeShader* GetCullCachedCS();
	ID3D11VertexShader* GetGrassVS();
	ID3D11PixelShader* GetGrassPS(bool deferredPass, bool reverseZ);
	ID3D11VertexShader* GetBakeVS();
	ID3D11PixelShader* GetBakePS();
	ID3D11ComputeShader* GetBakeMipCS();
	void ClearPixelShaderCache();

	bool initialized_ = false;
	bool worldReady_ = false;
	WorldspaceId activeWorldspaceId_ = kInvalidFormId;

	std::shared_ptr<const VirtualFileSystem> vfs_;
	CachedCellLoaderFn cachedCellLoader_;

	// Species cross-card Texture2DArray atlas (256x256 RGBA8, up to 160 slices, 2-view GPU-baked 3D NIFs)
	winrt::com_ptr<ID3D11Texture2D> atlasTex_;
	winrt::com_ptr<ID3D11ShaderResourceView> atlasSRV_;
	std::uint32_t atlasSliceCapacity_ = 0u;
	std::uint32_t nextAtlasSlice_ = 1u; // Slice 0 reserved for procedural green-blade fallback
	std::unordered_map<std::string, std::uint32_t> modelKeyToSlice_;

	// Reusable offscreen GPU 3D-NIF orthographic grass baker targets (512x512 2x SSAA -> 256x256x9 mips)
	winrt::com_ptr<ID3D11Texture2D> bakeColorTex_;
	winrt::com_ptr<ID3D11RenderTargetView> bakeColorRTV_;
	winrt::com_ptr<ID3D11ShaderResourceView> bakeColorSRV_;
	winrt::com_ptr<ID3D11Texture2D> bakeDepthTex_;
	winrt::com_ptr<ID3D11DepthStencilView> bakeDepthDSV_;
	winrt::com_ptr<ID3D11Texture2D> bakeMipTex_;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, kAtlasMipLevels> bakeMipSRVs_;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kAtlasMipLevels> bakeMipUAVs_;
	std::unique_ptr<ConstantBuffer> bakeParamsCB_;
	std::unique_ptr<ConstantBuffer> bakeMipGenCB_;
	winrt::com_ptr<ID3D11SamplerState> bakeLinearWrapSampler_;

	// Species metadata & LTEX -> GRAS material lookup buffers
	std::vector<GpuGrassSpeciesMeta> speciesMetaCPU_;
	bool speciesMetaDirty_ = false;
	std::unique_ptr<Buffer> speciesMetaBuf_;
	std::unique_ptr<Buffer> materialLutBuf_;
	std::uint32_t terrainLayerCount_ = 0u;

	// CPU-rasterized R8_UNORM building/bridge/wall exclusion mask
	winrt::com_ptr<ID3D11Texture2D> buildingMaskTex_;
	winrt::com_ptr<ID3D11ShaderResourceView> buildingMaskSRV_;
	std::uint32_t buildingFootprintsRasterized_ = 0u;

	// Procedural + unified output blade buffer & DrawInstancedIndirect args
	std::unique_ptr<Buffer> renderedBladesBuf_;
	std::unique_ptr<Buffer> indirectArgsBuf_;
	winrt::com_ptr<ID3D11UnorderedAccessView> instanceCountUAV_;
	std::array<winrt::com_ptr<ID3D11Buffer>, 2> countReadbackBufs_;
	std::uint32_t readbackWriteIdx_ = 0u;
	bool readbackPrimed_ = false;

	// Lazy species metadata for on-demand queueing when .cgid cells introduce new species
	std::vector<GrassSpeciesDesc> speciesDescsCPU_;
	std::vector<std::uint8_t> speciesQueuedFlags_;

	// Optional NGIO .cgid bounded GPU ring buffer (allocated lazily when cached cells arrive)
	std::unique_ptr<Buffer> cachedBladesBuf_;
	std::unique_ptr<Buffer> activeCachedSlotsBuf_;
	std::array<CachedCellSlot, kMaxCachedCells> cachedSlots_{};
	std::unordered_map<CellCoord, std::int32_t, CellCoordHash> cachedCellState_; // >=0 slot, -1 queued, -2 absent
	std::uint64_t frameCounter_ = 1u;
	Vec3 lastCameraPos_{};
	std::uint32_t cachedCellsResidentCount_ = 0u;
	std::uint32_t cachedBladesResidentCount_ = 0u;

	// Constant buffers & D3D11 pipeline state
	std::unique_ptr<ConstantBuffer> genParamsCB_;
	std::unique_ptr<ConstantBuffer> drawParamsCB_;
	winrt::com_ptr<ID3D11DepthStencilState> depthWriteStdZ_;
	winrt::com_ptr<ID3D11DepthStencilState> depthWriteRevZ_;
	winrt::com_ptr<ID3D11RasterizerState> rsDoubleSided_;
	winrt::com_ptr<ID3D11BlendState> opaqueBlendState_;
	winrt::com_ptr<ID3D11SamplerState> linearClampSampler_;
	winrt::com_ptr<ID3D11SamplerState> anisoClampSampler_;
	winrt::com_ptr<ID3D11ShaderResourceView> fallbackNeutralWhiteSRV_;

	// Compiled shaders
	ID3D11ComputeShader* generateCS_ = nullptr;
	ID3D11ComputeShader* cullCachedCS_ = nullptr;
	ID3D11VertexShader* grassVS_ = nullptr;
	ID3D11PixelShader* grassPSDeferred_ = nullptr;
	ID3D11PixelShader* grassPSForward_ = nullptr;
	ID3D11VertexShader* bakeVS_ = nullptr;
	ID3D11PixelShader* bakePS_ = nullptr;
	ID3D11ComputeShader* bakeMipCS_ = nullptr;
	bool cachedPSReverseZ_ = false;

	// Async background worker (species NIF/DDS decode + FoliageAlpha mips + optional .cgid cell loading)
	mutable std::mutex queueMutex_;
	std::condition_variable_any queueCv_;
	std::deque<SpeciesPrepareJob> speciesPrepareQueue_;
	std::deque<ReadySpeciesUpload> speciesReadyQueue_;
	std::deque<CachedCellLoadJob> cachedCellLoadQueue_;
	std::deque<ReadyCachedCellUpload> cachedCellReadyQueue_;
	std::jthread worker_;
	std::atomic<std::uint64_t> generation_{ 0u };

	// Diagnostics
	std::atomic<std::uint32_t> speciesResident_{ 0u };
	std::atomic<bool> usedCachedMode_{ false };
	std::atomic<std::uint32_t> lastDrawCalls_{ 0u };
	std::atomic<std::uint32_t> lastEmittedBlades_{ 0u };
};

} // namespace streamlod::adapter
