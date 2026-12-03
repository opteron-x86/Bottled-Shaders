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
	float reserved0 = 0.0f;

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
} // namespace TerrainShaderFlags

enum class TerrainPassKind : std::uint8_t
{
	DepthPrepass = 0,
	DeferredColor = 1,
	Reflections = 2
};

struct TerrainConfig
{
	// Geometry clipmap parameters (7 nested rings x 128x128 -> 2x sharper near-ring silhouettes in <= 6 draws)
	std::uint32_t numLevels = 7u;
	std::uint32_t gridSize = 128u;            // Even multiple of 4 (32..128; (128+1)^2 = 16,641 < 65,535 R16_UINT)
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
	float maxRenderDistance = 260000.0f;
	Vec3 cameraPos{};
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
	std::uint32_t lastRingsDrawn = 0u;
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

	// Starts async DDC lookup or WorldTerrainAtlas stitching for `worldspaceId` (zero main-thread hitch).
	// `worldIndex` is captured by shared_ptr so background building stays lifetime-safe across reloads.
	bool BeginWorldspace(
		ID3D11Device* device,
		std::shared_ptr<const WorldIndex> worldIndex,
		WorldspaceId worldspaceId,
		std::shared_ptr<const VirtualFileSystem> vfs,
		std::shared_ptr<const TruePbrCatalog> pbrCatalog,
		const TerrainConfig& config = {});

	// Convenience overload when caller already has a built/loaded WorldTerrainAtlas.
	bool BeginWorldspaceFromAtlas(
		ID3D11Device* device,
		WorldTerrainAtlas atlas,
		std::shared_ptr<const VirtualFileSystem> vfs,
		const TerrainConfig& config = {});

	// Uploads newly completed atlas/LTEX textures and bakes up to `maxPagesPerFrame` (0 = config default)
	// nearest RVT physical pages around `cameraPos` on the render thread.
	void Tick(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		const Vec3& cameraPos,
		std::uint32_t maxPagesPerFrame = 0u);

	// Renders M2 CDLOD clipmap terrain (and optional distant water plane) for DepthPrepass,
	// Deferred G-Buffer, or Water Reflections.
	void Render(ID3D11DeviceContext* ctx, const TerrainRenderInput& input);

	[[nodiscard]] bool IsInitialized() const noexcept { return initialized_; }
	[[nodiscard]] bool IsAtlasReady() const noexcept { return atlasReady_.load(std::memory_order_acquire); }
	[[nodiscard]] WorldspaceId GetActiveWorldspaceId() const noexcept { return activeWorldspaceId_; }
	[[nodiscard]] TerrainStats GetStats() const;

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
	bool UploadWorldspaceAtlas(ID3D11Device* device, ID3D11DeviceContext* ctx, WorldTerrainAtlas&& atlas, bool fromCache);
	void ResetRvtPoolVirtualState(ID3D11DeviceContext* ctx, RvtPool& pool);

	void DrainReadyMaterialUploads(ID3D11Device* device, std::uint32_t maxUploads);
	void MarkUpgradesForPool(RvtPool& pool);
	void EnqueueMaterialsForTile(const RvtPool& pool, std::uint32_t tileX, std::uint32_t tileY);
	[[nodiscard]] bool AreTileMaterialsReady(const RvtPool& pool, std::uint32_t tileX, std::uint32_t tileY) const noexcept;
	[[nodiscard]] bool TileHasValidLand(const RvtPool& pool, std::uint32_t tileX, std::uint32_t tileY) const noexcept;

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
	winrt::com_ptr<ID3D11Texture2D> texWorldNormal_;
	winrt::com_ptr<ID3D11ShaderResourceView> srvWorldNormal_;
	winrt::com_ptr<ID3D11Texture2D> texVertexColor_;
	winrt::com_ptr<ID3D11ShaderResourceView> srvVertexColor_;
	winrt::com_ptr<ID3D11Texture2D> texSplatWeights_;
	winrt::com_ptr<ID3D11ShaderResourceView> srvSplatWeights_;

	// Clipmap geometry index buffers (1 full grid for level 0 + 4 parity-offset hollow rings for levels 1..N-1)
	winrt::com_ptr<ID3D11Buffer> fullGridIndexBuf_;
	std::uint32_t fullGridIndexCount_ = 0u;
	std::array<winrt::com_ptr<ID3D11Buffer>, 4> hollowIndexBuf_{};
	std::array<std::uint32_t, 4> hollowIndexCount_{};
	std::uint32_t builtGridSize_ = 0u;

	// 2-Tier Cascaded RVT physical page pools & virtual tile indirections
	RvtPool farRvt_{};  // Tier 1: 2x2 cells (8192u) per 256px slice (32u/texel, ~65k radius)
	RvtPool nearRvt_{}; // Tier 0: 1x1 cell  (4096u) per 512px slice ( 8u/texel, ~22k radius)
	std::uint64_t rvtTickFrame_ = 1u;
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
	bool lastWaterActive_ = false;
	std::atomic<bool> warnedDdcWriteFail_{ false };
};

} // namespace streamlod::adapter
