#pragma once

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "HostBridge.h"
#include "streamlod/BsaArchive.h"
#include "streamlod/DiskCache.h"
#include "streamlod/PbrCatalog.h"
#include "streamlod/SeasonSwapCatalog.h"
#include "streamlod/TerrainBuilder.h"
#include "streamlod/TerrainTypes.h"
#include "streamlod/Types.h"
#include "streamlod/WorldIndex.h"

namespace streamlod::adapter
{
// Constant buffer matching `TerrainClipmap.hlsl` (`cbuffer TerrainParams : register(b1)`).
struct alignas(16) TerrainParamsCB
{
	float ringOrigin[2]{ 0.0f, 0.0f };
	float ringSpacing = 128.0f;
	float enableMorph = 1.0f;

	std::uint32_t gridSize = 128u;
	float halfGridSize = 64.0f;
	float morphStart = 5376.0f;
	float invMorphRange = 1.0f / 2048.0f;

	float atlasWorldMin[2]{ 0.0f, 0.0f };
	float atlasInvWorldSize[2]{ 1.0f / 4096.0f, 1.0f / 4096.0f };

	float atlasTexSize[2]{ 33.0f, 33.0f };
	float atlasInvTexSize[2]{ 1.0f / 33.0f, 1.0f / 33.0f };

	float minHeight = -2048.0f;
	float heightRange = 4096.0f;
	float defaultLandHeight = -2048.0f;
	float defaultWaterHeight = -14000.0f;

	std::uint32_t activeMaskLo = 0u;
	std::uint32_t activeMaskHi = 0u;
	std::uint32_t terrainFlags = 0u;
	float activeCellMargin = 64.0f;

	float rvtWorldOrigin[2]{ 0.0f, 0.0f };
	float rvtInvTileWorldSize = 1.0f / 8192.0f;
	float rvtUvPerWorldUnit = 1.0f / 8192.0f;

	std::uint32_t rvtGridWidth = 0u;
	std::uint32_t rvtGridHeight = 0u;
	float rvtInnerUvScale = 1.0f;
	float rvtInnerUvBias = 0.0f;

	float rvtFadeStart = 48000.0f;
	float rvtInvFadeWidth = 1.0f / 16384.0f;
	float macroNoiseStrength = 0.06f;
	float activeCellSkirtDepress = 28.0f;

	std::uint32_t ringLevel = 0u;
	float maxRenderDistance = 260000.0f;
	float microDetailStrength = 0.55f;
	float heightmapMaxMip = 0.0f;

	float nearRvtWorldOrigin[2]{ 0.0f, 0.0f };
	float nearRvtInvTileWorldSize = 1.0f / 4096.0f;
	float nearRvtUvPerWorldUnit = 1.0f / 4096.0f;

	std::uint32_t nearRvtGridWidth = 0u;
	std::uint32_t nearRvtGridHeight = 0u;
	float nearRvtInnerUvScale = 1.0f;
	float nearRvtInnerUvBias = 0.0f;

	float nearRvtFadeStart = 16384.0f;
	float nearRvtInvFadeWidth = 1.0f / 6144.0f;
	float nearRvtReserved[2]{ 0.0f, 0.0f };
};
STATIC_ASSERT_ALIGNAS_16(TerrainParamsCB);
static_assert(sizeof(TerrainParamsCB) == 208, "TerrainParamsCB must be 208 bytes (13 x float4)");

// Constant buffer matching `TerrainRvtBake.hlsl` (`cbuffer RvtBakeParams : register(b0)`).
struct alignas(16) TerrainRvtBakeCB
{
	float ndcMin[2]{ -1.0f, 1.0f };
	float ndcMax[2]{ 1.0f, -1.0f };

	float worldMin[2]{ 0.0f, 0.0f };
	float worldSize[2]{ 2048.0f, 2048.0f };

	float atlasWorldMin[2]{ 0.0f, 0.0f };
	float atlasInvWorldSize[2]{ 1.0f / 4096.0f, 1.0f / 4096.0f };

	float atlasTexSize[2]{ 33.0f, 33.0f };
	float atlasInvTexSize[2]{ 1.0f / 33.0f, 1.0f / 33.0f };

	float splatUvMin[2]{ 0.0f, 0.0f };
	float splatUvMax[2]{ 1.0f, 1.0f };

	float splatTexSize[2]{ 17.0f, 17.0f };
	float splatInvTexSize[2]{ 1.0f / 17.0f, 1.0f / 17.0f };

	float uvScalePerWorldUnit = 24.0f / 4096.0f;
	float detailNormalStrength = 0.75f;
	float macroNoiseStrength = 0.06f;
	std::uint32_t layerFlagsMask = 0u;

	float layerRoughnessScale[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
	float layerRoughnessOffset[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	float layerSpecExponent[4]{ 30.0f, 30.0f, 30.0f, 30.0f };
};
STATIC_ASSERT_ALIGNAS_16(TerrainRvtBakeCB);
static_assert(sizeof(TerrainRvtBakeCB) == 160, "TerrainRvtBakeCB must be 160 bytes (10 x float4)");

namespace TerrainShaderFlags
{
inline constexpr std::uint32_t ActiveCellCutout = 1u << 0;
inline constexpr std::uint32_t WaterPass = 1u << 1;
inline constexpr std::uint32_t EnableRvt = 1u << 2;
inline constexpr std::uint32_t EnableDistantWater = 1u << 3;
inline constexpr std::uint32_t EnableNearRvt = 1u << 4;
inline constexpr std::uint32_t HasOcean = 1u << 5;
inline constexpr std::uint32_t EnableMacroAtlas = 1u << 6;
} // namespace TerrainShaderFlags

enum class TerrainPassKind : std::uint8_t
{
	DepthPrepass = 0,
	DeferredColor = 1,
	Reflections = 2
};

struct TerrainConfig
{
	// Geometry clipmap parameters (sector-culled R32_UINT CDLOD rings spanning >= 524,288u radius)
	// numLevels is auto-scaled to match gridSize (128->7, 256->6, 512->5) unless overridden.
	std::uint32_t numLevels = 5u;
	std::uint32_t gridSize = 512u;            // 128 (Compact), 256 (Balanced), or 512 (High — 4x sharper mountains!)
	float baseGridSpacing = 128.0f;           // Matches Skyrim TESObjectLAND 128u vertex spacing

	// Far-Ring Runtime Virtual Texturing (RVT) physical page pool (2x2 cells = 8192u/tile -> 32u/texel)
	std::uint32_t rvtPageResolution = 256u;   // Power of 2 (128..512)
	std::uint32_t rvtPageCount = 256u;        // Physical slices in Texture2DArray (32..512)
	std::uint32_t rvtGutterTexels = 4u;       // Neighbor border overlap texels for seam-free mips
	std::uint32_t cellsPerRvtTile = 2u;       // 2x2 cells (8192x8192u) per Far RVT tile -> 256 pages = 1,024 cells!

	// Near-Ring Cascaded High-Res RVT physical page pool (1x1 cell = 4096u/tile -> 8u/texel @ 512px = 4x sharper!)
	bool enableNearRvt = true;
	std::uint32_t nearRvtPageResolution = 512u; // Power of 2 (256 balanced or 512 high-res)
	std::uint32_t nearRvtPageCount = 128u;      // Physical slices covering ~11x11 cell diameter (~45,000u)

	// Tier 2 — Whole-Worldspace Global Macro Atlas (100% continent coverage out to 524,288u+, zero fade-out!)
	// 0 = Auto (4096x4096 for large worlds > 96 cells, 2048x2048 for smaller worlds), 1 = 2048, 2 = 4096, 3 = Off
	std::uint32_t macroAtlasMode = 0u;
	std::uint32_t maxMacroChunksPerFrame = 4u;  // 4x4-cell chunks baked per frame until 100% complete (then 0 ms!)

	// Streaming & bake budgets
	std::uint32_t maxPagesBakedPerFrame = 6u; // Render-thread GPU RVT page bake budget (Near prioritized first)
	std::uint32_t maxTexUploadsPerFrame = 8u; // Render-thread LTEX DDS upload budget
	std::uint32_t maxLayerTexDim = 512u;      // Mip-clamp LTEX textures to keep VRAM lean

	// Surface & handoff tuning
	float textureRepeatsPerCell = 24.0f;
	float detailNormalStrength = 0.75f;
	float macroNoiseStrength = 0.06f;
	float microDetailStrength = 0.55f;        // Steep-slope cliff crag & snow micro-grain perturbation strength
	float activeCellMargin = 64.0f;           // Inward overlap skirt under loaded TESObjectLAND
	float activeCellSkirtDepress = 28.0f;     // Interior Z depression to prevent Z-fighting & border peek
	std::uint32_t atlasSamplesPerCell = 32u;  // 32 = full 128u VHGT resolution
	std::filesystem::path ddcRoot = "Data\\SKSE\\Plugins\\StreamLOD\\DDC";
};

struct TerrainRenderInput
{
	TerrainPassKind passKind = TerrainPassKind::DeferredColor;
	bool reverseZ = false;
	bool enableRvt = true;
	bool enableNearRvt = true;
	bool enableDistantWater = true;
	bool enableActiveCellCutout = true;
	bool bindTargets = false; // Set true if caller hasn't already bound kMAIN DSV / Deferred G-Buffer
	bool hasFrustum = false;
	float maxRenderDistance = 260000.0f;
	Vec3 cameraPos{};
	FrustumPlanes frustum{};
	ActiveCellGrid activeCells{};
	ID3D11Buffer* renderParamsCB = nullptr; // StreamLOD::RenderParamsCB (b0)
	ID3D11Buffer* cellFadeCB = nullptr;     // StreamLOD::CellFadeCB (b2)
	ID3D11Buffer* perFrameCB = nullptr;     // b12 override (nullptr -> *globals::game::perFrame.get())
};

struct TerrainStats
{
	bool atlasReady = false;
	bool atlasBuilding = false;
	bool atlasFromCache = false;
	std::uint32_t atlasWidth = 0u;
	std::uint32_t atlasHeight = 0u;
	std::uint32_t atlasCellsX = 0u;
	std::uint32_t atlasCellsY = 0u;
	std::uint32_t materialCount = 0u;
	std::uint32_t residentMaterials = 0u;
	std::uint32_t pendingMaterials = 0u;
	std::uint32_t uniqueTexturesResident = 0u;
	std::uint32_t rvtGridWidth = 0u;
	std::uint32_t rvtGridHeight = 0u;
	std::uint32_t rvtPageCapacity = 0u;
	std::uint32_t rvtPagesBaked = 0u;
	std::uint32_t rvtPagesFullDetail = 0u;
	std::uint32_t rvtEvictions = 0u;
	std::uint32_t nearRvtGridWidth = 0u;
	std::uint32_t nearRvtGridHeight = 0u;
	std::uint32_t nearRvtPageCapacity = 0u;
	std::uint32_t nearRvtPagesBaked = 0u;
	std::uint32_t nearRvtPagesFullDetail = 0u;
	std::uint32_t nearRvtEvictions = 0u;
	std::uint32_t macroAtlasResolution = 0u;
	std::uint32_t macroChunksTotal = 0u;
	std::uint32_t macroChunksBaked = 0u;
	std::uint32_t macroChunksFullDetail = 0u;
	std::uint32_t clipmapGridSize = 0u;
	std::uint32_t lastRingsDrawn = 0u;
	std::uint32_t lastDrawCalls = 0u;
	std::uint32_t lastSectorsDrawn = 0u;
	std::uint32_t lastSectorsCulled = 0u;
	bool waterPlaneActive = false;
};

// Milestone 2 — GPU Geometry Clipmap (CDLOD) + Runtime Virtual Texturing (RVT) Terrain Manager.
// Owns:
//   - Async WorldTerrainAtlas builder + DDC (`terrain/<hash>.trn`) loader
//   - Nested snap-to-2x-spacing clipmap index buffers (full center + 4 parity-aligned hollow rings)
//   - Physical RVT Albedo + NormalRoughnessAO Texture2DArray pools with per-slice hardware mipmaps
//   - Virtual tile indirection texture (R16_UINT) + proximity-prioritized LRU page allocator
//   - Async LTEX -> TXST mip-clamped DDS texture streamer + budgeted GPU RVT baker
//   - DepthPrepass, Deferred G-Buffer, Forward/Reflections, and optional Distant Water rendering.
class GpuTerrainManager
{
public:
	~GpuTerrainManager();

	void SetupResources(const TerrainConfig& config = {});
	void ClearShaderCache();
	void Release();
	void PauseForCacheClear();

	// Starts async DDC lookup or WorldTerrainAtlas stitching for `worldspaceId` (zero main-thread hitch).
	// `worldIndex` is captured by shared_ptr so background building stays lifetime-safe across reloads.
	bool BeginWorldspace(
		ID3D11Device* device,
		std::shared_ptr<const WorldIndex> worldIndex,
		WorldspaceId worldspaceId,
		std::shared_ptr<const VirtualFileSystem> vfs,
		std::shared_ptr<const TruePbrCatalog> pbrCatalog,
		const TerrainConfig& config = {},
		bool allowParentCompositing = true,
		std::shared_ptr<const SeasonSwapCatalog> seasonCatalog = nullptr,
		Season activeSeason = Season::Default,
		std::string_view seasonWorldspaceEdid = {});

	// Convenience overload when caller already has a built/loaded WorldTerrainAtlas.
	bool BeginWorldspaceFromAtlas(
		ID3D11Device* device,
		WorldTerrainAtlas atlas,
		std::shared_ptr<const VirtualFileSystem> vfs,
		const TerrainConfig& config = {});

	// Uploads newly completed atlas/LTEX textures and bakes up to `maxPagesPerFrame` (0 = config default)
	// nearest RVT physical pages + frustum-prioritized Global Macro Atlas chunks around `cameraPos`.
	void Tick(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		const Vec3& cameraPos,
		std::uint32_t maxPagesPerFrame = 0u,
		const FrustumPlanes* frustum = nullptr);

	// Renders M2 CDLOD clipmap terrain (and optional distant water plane) for DepthPrepass,
	// Deferred G-Buffer, or Water Reflections.
	void Render(ID3D11DeviceContext* ctx, const TerrainRenderInput& input);

	[[nodiscard]] bool IsInitialized() const noexcept { return initialized_; }
	[[nodiscard]] bool IsAtlasReady() const noexcept { return atlasReady_.load(std::memory_order_acquire); }
	[[nodiscard]] WorldspaceId GetActiveWorldspaceId() const noexcept { return activeWorldspaceId_; }
	[[nodiscard]] std::uint64_t GetAtlasUploadGeneration() const noexcept { return atlasUploadGeneration_.load(std::memory_order_acquire); }
	[[nodiscard]] TerrainStats GetStats() const;

	// M6 Coverage-aware suppression query (O(cells in box), safe on render thread when IsAtlasReady()):
	// Returns fraction [0..1] of cells overlapping [minX..maxX, minY..maxY] that have valid LAND data.
	[[nodiscard]] float GetLandCoverageFraction(float minX, float minY, float maxX, float maxY) const noexcept;
	[[nodiscard]] bool HasLandAtCell(std::int32_t cellX, std::int32_t cellY) const noexcept;

	// M6 Live TerrainShadows heightmap feed (North-at-top R16_UNORM <= 2048px) & M7 Distant Grass SRVs.
	[[nodiscard]] const WorldTerrainAtlas& GetAtlasMeta() const noexcept { return atlasMeta_; }
	[[nodiscard]] ID3D11Texture2D* GetTerrainShadowsHeightmap() const noexcept { return texTerrainShadowsHeight_.get(); }
	[[nodiscard]] ID3D11ShaderResourceView* GetHeightmapSRV() const noexcept { return srvHeightmap_.get(); }
	[[nodiscard]] ID3D11ShaderResourceView* GetWorldNormalSRV() const noexcept { return srvWorldNormal_.get(); }
	[[nodiscard]] ID3D11ShaderResourceView* GetVertexColorSRV() const noexcept { return srvVertexColor_.get(); }
	[[nodiscard]] ID3D11ShaderResourceView* GetQuadPalettesSRV() const noexcept { return srvQuadPalettes_.get(); }
	[[nodiscard]] ID3D11ShaderResourceView* GetSplatWeightsSRV() const noexcept { return srvSplatWeights_.get(); }
	[[nodiscard]] ID3D11ShaderResourceView* GetMacroAlbedoSRV() const noexcept { return macroAtlas_.albedoSRV.get(); }

private:
	enum class MaterialLoadState : std::uint8_t
	{
		Pending = 0,
		Queued = 1,
		Ready = 2,
		Failed = 3
	};

	struct ResidentMaterial
	{
		TerrainLayerMaterial info{};
		MaterialLoadState state = MaterialLoadState::Pending;
		winrt::com_ptr<ID3D11ShaderResourceView> diffuseSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> normalSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> rmaosSRV;
	};

	struct MaterialReadJob
	{
		std::uint64_t generation = 0u;
		std::uint32_t materialIndex = 0u;
		std::string diffusePath;
		std::string normalPath;
		std::string rmaosPath;
	};

	struct ReadyMaterialUpload
	{
		std::uint64_t generation = 0u;
		std::uint32_t materialIndex = 0u;
		std::string diffusePath;
		std::string normalPath;
		std::string rmaosPath;
		std::vector<std::uint8_t> diffuseDds;
		std::vector<std::uint8_t> normalDds;
		std::vector<std::uint8_t> rmaosDds;
	};

	struct ReadyAtlasPayload
	{
		std::uint64_t generation = 0u;
		WorldTerrainAtlas atlas;
		bool fromCache = false;
	};

	struct RvtPhysicalSlice
	{
		winrt::com_ptr<ID3D11RenderTargetView> albedoRTV;
		winrt::com_ptr<ID3D11RenderTargetView> normalRoughRTV;
		winrt::com_ptr<ID3D11ShaderResourceView> albedoSliceSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> normalRoughSliceSRV;
		std::int32_t ownerTileX = -1;
		std::int32_t ownerTileY = -1;
		std::uint64_t lastUsedFrame = 0u;
		bool provisional = false;
	};

	struct RvtTileState
	{
		std::uint16_t physicalSlice = 0xFFFFu;
		bool needsUpgrade = false;
		std::uint64_t firstWantedFrame = 0u;
	};

	struct RvtPool
	{
		std::uint32_t cellsPerTile = 2u;
		std::uint32_t poolRes = 0u;
		std::uint32_t poolCount = 0u;
		std::uint32_t gutterTexels = 4u;

		winrt::com_ptr<ID3D11Texture2D> albedoArray;
		winrt::com_ptr<ID3D11ShaderResourceView> albedoSRV;
		winrt::com_ptr<ID3D11Texture2D> normalRoughArray;
		winrt::com_ptr<ID3D11ShaderResourceView> normalRoughSRV;
		std::vector<RvtPhysicalSlice> slices;

		std::uint32_t gridWidth = 0u;
		std::uint32_t gridHeight = 0u;
		float worldOriginX = 0.0f;
		float worldOriginY = 0.0f;
		float tileWorldSize = 8192.0f;
		std::vector<std::uint8_t> tileHasLandMask; // 1 per virtual tile if any cell in tile has real LAND
		std::vector<RvtTileState> tiles;
		std::vector<std::uint16_t> indirectionCPU;
		winrt::com_ptr<ID3D11Texture2D> indirectionTex;
		winrt::com_ptr<ID3D11ShaderResourceView> indirectionSRV;
		std::uint32_t evictions = 0u;

		[[nodiscard]] bool IsPoolAllocated() const noexcept
		{
			return poolRes > 0u && poolCount > 0u && albedoArray && albedoSRV && normalRoughArray && normalRoughSRV;
		}

		[[nodiscard]] bool IsReadyForSampling() const noexcept
		{
			return IsPoolAllocated() && gridWidth > 0u && gridHeight > 0u && indirectionSRV != nullptr;
		}
	};

	struct ClipmapSector
	{
		std::uint32_t indexStart = 0u;
		std::uint32_t indexCount = 0u;
		std::uint16_t minQuadX = 0u;
		std::uint16_t minQuadY = 0u;
		std::uint16_t maxQuadX = 0u; // exclusive
		std::uint16_t maxQuadY = 0u; // exclusive
	};

	struct ClipmapRingMesh
	{
		winrt::com_ptr<ID3D11Buffer> indexBuf;
		std::uint32_t totalIndexCount = 0u;
		std::vector<ClipmapSector> sectors;
	};

	struct MacroChunkState
	{
		bool hasLand = false;
		bool baked = false;
		bool provisional = false;
		bool needsUpgrade = false;
		std::uint64_t firstWantedFrame = 0u;
	};

	struct MacroAtlas
	{
		std::uint32_t resolution = 0u;
		std::uint32_t cellsPerChunk = 4u;
		std::uint32_t chunksX = 0u;
		std::uint32_t chunksY = 0u;
		std::uint32_t landChunkCount = 0u;
		std::uint32_t bakedChunkCount = 0u;
		std::uint32_t fullDetailChunkCount = 0u;
		std::uint32_t dirtyFramesSinceMip = 0u;
		bool mipsDirty = false;

		winrt::com_ptr<ID3D11Texture2D> albedoTex;
		winrt::com_ptr<ID3D11ShaderResourceView> albedoSRV;
		winrt::com_ptr<ID3D11RenderTargetView> albedoRTV;

		winrt::com_ptr<ID3D11Texture2D> normalRoughTex;
		winrt::com_ptr<ID3D11ShaderResourceView> normalRoughSRV;
		winrt::com_ptr<ID3D11RenderTargetView> normalRoughRTV;

		std::vector<MacroChunkState> chunks;

		[[nodiscard]] bool IsAllocated() const noexcept
		{
			return resolution > 0u && albedoTex && albedoSRV && albedoRTV &&
			       normalRoughTex && normalRoughSRV && normalRoughRTV;
		}

		[[nodiscard]] bool IsReadyForSampling() const noexcept
		{
			return IsAllocated() && chunksX > 0u && chunksY > 0u && bakedChunkCount > 0u;
		}
	};

	void StopWorkers();
	void TexWorkerLoop(std::stop_token st);
	void ProcessMaterialReadJob(MaterialReadJob&& job);

	bool CreateStaticPipelineResources(ID3D11Device* device);
	bool BuildClipmapIndexBuffers(ID3D11Device* device);
	bool AllocateRvtPagePools(ID3D11Device* device);
	bool AllocateSingleRvtPool(
		ID3D11Device* device,
		RvtPool& pool,
		std::uint32_t res,
		std::uint32_t count,
		std::uint32_t cellsPerTile,
		std::uint32_t gutterTexels,
		const char* debugPrefix);
	void ReleaseRvtPool(RvtPool& pool);
	bool InitRvtPoolForAtlas(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		RvtPool& pool,
		const WorldTerrainAtlas& atlas,
		const char* indirectionDebugName);
	bool InitMacroAtlasForAtlas(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		const WorldTerrainAtlas& atlas);
	void ReleaseMacroAtlas();
	void BuildTileHeightBounds(const WorldTerrainAtlas& atlas);
	void QueryWorldHeightBounds(
		float minX,
		float minY,
		float maxX,
		float maxY,
		float& outMinZ,
		float& outMaxZ) const noexcept;
	bool UploadWorldspaceAtlas(ID3D11Device* device, ID3D11DeviceContext* ctx, WorldTerrainAtlas&& atlas, bool fromCache);
	void ResetRvtPoolVirtualState(ID3D11DeviceContext* ctx, RvtPool& pool);

	void DrainReadyMaterialUploads(ID3D11Device* device, std::uint32_t maxUploads);
	void MarkUpgradesForPool(RvtPool& pool);
	void MarkUpgradesForMacroAtlas();
	void EnqueueMaterialsForTile(const RvtPool& pool, std::uint32_t tileX, std::uint32_t tileY);
	void EnqueueMaterialsForMacroChunk(std::uint32_t chunkX, std::uint32_t chunkY);
	void EnqueueRemainingWorldMaterials(std::uint32_t maxEnqueue);
	[[nodiscard]] bool AreTileMaterialsReady(const RvtPool& pool, std::uint32_t tileX, std::uint32_t tileY) const noexcept;
	[[nodiscard]] bool AreMacroChunkMaterialsReady(std::uint32_t chunkX, std::uint32_t chunkY) const noexcept;
	[[nodiscard]] bool TileHasValidLand(const RvtPool& pool, std::uint32_t tileX, std::uint32_t tileY) const noexcept;
	void TickMacroAtlas(
		ID3D11DeviceContext* ctx,
		const Vec3& cameraPos,
		const FrustumPlanes* frustum,
		std::uint32_t maxChunksThisFrame);
	bool BakeMacroChunksBatch(
		ID3D11DeviceContext* ctx,
		std::span<const std::pair<std::uint32_t, std::uint32_t>> chunkCoords,
		std::vector<bool>& outProvisionals);

	struct RvtTileCandidate
	{
		std::uint32_t tx = 0u;
		std::uint32_t ty = 0u;
		std::int64_t distSq = 0;
		bool isUpgrade = false;
	};
	void GatherRvtCandidates(
		RvtPool& pool,
		const Vec3& cameraPos,
		std::int32_t& outCamTileX,
		std::int32_t& outCamTileY,
		std::vector<RvtTileCandidate>& outCandidates);
	void BakeRvtCandidates(
		ID3D11DeviceContext* ctx,
		RvtPool& pool,
		std::int32_t camTileX,
		std::int32_t camTileY,
		const std::vector<RvtTileCandidate>& candidates,
		std::uint32_t& ioRemainingBudget);

	std::uint16_t SelectOrEvictRvtSlice(
		RvtPool& pool,
		std::uint32_t tileX,
		std::uint32_t tileY,
		std::int32_t camTileX,
		std::int32_t camTileY,
		bool& outEvicted,
		std::int32_t& outOldTileX,
		std::int32_t& outOldTileY);
	bool BakeRvtSlice(
		ID3D11DeviceContext* ctx,
		RvtPool& pool,
		std::uint32_t tileX,
		std::uint32_t tileY,
		std::uint16_t sliceIndex,
		bool& outIsProvisional);
	void UploadRvtIndirectionTexture(ID3D11DeviceContext* ctx, const RvtPool& pool);

	winrt::com_ptr<ID3D11ShaderResourceView> AcquireOrUploadTexture(
		ID3D11Device* device,
		const std::string& normPath,
		std::span<const std::uint8_t> ddsBytes,
		std::uint32_t maxDim);

	ID3D11VertexShader* GetClipmapVS();
	ID3D11PixelShader* GetClipmapPS(bool deferredPass, bool reverseZ);
	ID3D11PixelShader* GetClipmapDepthPS(bool reverseZ);
	ID3D11VertexShader* GetRvtBakeVS();
	ID3D11PixelShader* GetRvtBakePS();
	void ClearClipmapPixelShaders();

	TerrainConfig config_{};
	std::unique_ptr<DiskCache> diskCache_;
	std::shared_ptr<const VirtualFileSystem> vfs_;

	bool initialized_ = false;
	WorldspaceId activeWorldspaceId_ = kInvalidFormId;
	std::atomic<std::uint64_t> generation_{ 0u };
	std::atomic<bool> atlasReady_{ false };
	std::atomic<bool> atlasBuilding_{ false };
	bool atlasFromCache_ = false;

	// CPU copy of active worldspace atlas metadata + quad palettes (height/normal/vclr arrays released after GPU upload)
	WorldTerrainAtlas atlasMeta_{};

	// Worldspace GPU terrain atlas textures
	winrt::com_ptr<ID3D11Texture2D> texHeightmap_;
	winrt::com_ptr<ID3D11ShaderResourceView> srvHeightmap_;
	float heightmapMaxMip_ = 0.0f;
	winrt::com_ptr<ID3D11Texture2D> texWorldNormal_;
	winrt::com_ptr<ID3D11ShaderResourceView> srvWorldNormal_;
	winrt::com_ptr<ID3D11Texture2D> texVertexColor_;
	winrt::com_ptr<ID3D11ShaderResourceView> srvVertexColor_;
	winrt::com_ptr<ID3D11Texture2D> texSplatWeights_;
	winrt::com_ptr<ID3D11ShaderResourceView> srvSplatWeights_;
	winrt::com_ptr<ID3D11Texture2D> texQuadPalettes_;
	winrt::com_ptr<ID3D11ShaderResourceView> srvQuadPalettes_;
	winrt::com_ptr<ID3D11Texture2D> texTerrainShadowsHeight_; // North-at-top R16_UNORM (<= 2048px) for live TerrainShadows
	std::vector<std::uint8_t> landCellMask_;                  // Compact per-cell LAND validity mask for O(1) coverage queries
	std::atomic<std::uint64_t> atlasUploadGeneration_{ 0u };

	// Per-tile (2x2 cells) min/max height bounds for tight 3D clipmap sector frustum culling
	std::uint32_t boundsGridW_ = 0u;
	std::uint32_t boundsGridH_ = 0u;
	std::uint32_t boundsCellsPerTile_ = 2u;
	std::vector<float> boundsMinZ_;
	std::vector<float> boundsMaxZ_;

	// Sector-bucketed R32_UINT clipmap geometry (1 full center + 4 parity-offset hollow rings)
	ClipmapRingMesh fullGridMesh_{};
	std::array<ClipmapRingMesh, 4> hollowRingMeshes_{};
	std::uint32_t builtGridSize_ = 0u;

	// 3-Tier Cascaded Terrain Texturing:
	//   Tier 0 (Near RVT):    1x1 cell (4096u) per 256/512px slice (~22k radius)
	//   Tier 1 (Far/Mid RVT): 2x2 cells (8192u) per 256px slice (~66k radius)
	//   Tier 2 (Macro Atlas): 100% whole worldspace (2048/4096px, zero fade-out ever!)
	RvtPool farRvt_{};
	RvtPool nearRvt_{};
	MacroAtlas macroAtlas_{};
	std::uint64_t rvtTickFrame_ = 1u;
	std::uint32_t materialPrefetchCursor_ = 0u;
	bool lastStochasticTilingEnabled_ = true;
	bool hasStochasticTilingState_ = false;

	// Resident LTEX materials & deduplicated mip-clamped GPU texture cache
	std::vector<ResidentMaterial> materials_;
	std::unordered_map<std::string, winrt::com_ptr<ID3D11ShaderResourceView>> textureCache_;
	winrt::com_ptr<ID3D11ShaderResourceView> fallbackDiffuseSRV_;
	winrt::com_ptr<ID3D11ShaderResourceView> fallbackFlatNormalSRV_;
	winrt::com_ptr<ID3D11ShaderResourceView> fallbackRmaosSRV_;

	// Constant buffers & D3D11 pipeline states
	std::unique_ptr<ConstantBuffer> terrainParamsCB_;
	std::unique_ptr<ConstantBuffer> rvtBakeCB_;
	winrt::com_ptr<ID3D11DepthStencilState> dsStateStandardZ_;
	winrt::com_ptr<ID3D11DepthStencilState> dsStateReverseZ_;
	winrt::com_ptr<ID3D11DepthStencilState> dsStateDisabled_;
	winrt::com_ptr<ID3D11RasterizerState> rsStateSolid_;
	winrt::com_ptr<ID3D11RasterizerState> rsStateDoubleSided_;
	winrt::com_ptr<ID3D11BlendState> blendStateOpaque_;
	winrt::com_ptr<ID3D11SamplerState> linearClampSampler_;
	winrt::com_ptr<ID3D11SamplerState> anisoWrapSampler_;

	// Compiled shaders
	ID3D11VertexShader* clipmapVS_ = nullptr;
	ID3D11PixelShader* clipmapPSDeferred_ = nullptr;
	ID3D11PixelShader* clipmapPSForward_ = nullptr;
	ID3D11PixelShader* clipmapPSDepth_ = nullptr;
	bool cachedPSReverseZ_ = false;
	ID3D11VertexShader* rvtBakeVS_ = nullptr;
	ID3D11PixelShader* rvtBakePS_ = nullptr;

	// Async background atlas builder & LTEX DDS streamer
	std::jthread atlasWorker_;
	mutable std::mutex readyAtlasMutex_;
	std::optional<ReadyAtlasPayload> readyAtlas_;

	mutable std::mutex texSeenMutex_;
	std::unordered_set<std::string> knownTextures_;
	mutable std::mutex texQueueMutex_;
	std::condition_variable_any texQueueCv_;
	std::deque<MaterialReadJob> materialReadQueue_;
	std::deque<ReadyMaterialUpload> materialUploadQueue_;
	std::jthread texWorker_;

	// Diagnostics
	std::uint32_t lastRingsDrawn_ = 0u;
	std::uint32_t lastDrawCalls_ = 0u;
	std::uint32_t lastSectorsDrawn_ = 0u;
	std::uint32_t lastSectorsCulled_ = 0u;
	bool lastWaterActive_ = false;
	std::atomic<bool> warnedDdcWriteFail_{ false };
};

} // namespace streamlod::adapter
