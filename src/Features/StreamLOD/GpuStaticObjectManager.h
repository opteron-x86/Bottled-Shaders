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
#include "streamlod/MeshSimplifier.h"
#include "streamlod/NifLoader.h"
#include "streamlod/PbrCatalog.h"
#include "streamlod/StaticObjectTypes.h"
#include "streamlod/WorldIndex.h"

namespace streamlod::adapter
{
// Material bit flags shared byte-for-byte with `adapter/Shaders/StreamLOD/StaticObject3D.hlsl`.
namespace StaticMeshMaterialFlags
{
constexpr std::uint32_t None = 0u;
constexpr std::uint32_t AlphaTest = 1u << 0;
constexpr std::uint32_t VertexColors = 1u << 1;
constexpr std::uint32_t DoubleSided = 1u << 2;
constexpr std::uint32_t TruePbr = 1u << 3;
constexpr std::uint32_t Foliage = 1u << 4;
constexpr std::uint32_t HasNormalMap = 1u << 5;
constexpr std::uint32_t DirectionalSnow = 1u << 6;
constexpr std::uint32_t ModelSpaceNormals = 1u << 7;
constexpr std::uint32_t HasGlowMap = 1u << 8;
constexpr std::uint32_t ExternalEmittance = 1u << 9;
} // namespace StaticMeshMaterialFlags

// Per-model GPU bucket descriptor uploaded to `StructuredBuffer<GpuStaticModelBucket>`.
// Byte layout MUST match `adapter/Shaders/StreamLOD/CullStatics.cs.hlsl` (32 bytes, 16-byte aligned).
struct alignas(16) GpuStaticModelBucket
{
	float boundCenterX = 0.0f;
	float boundCenterY = 0.0f;
	float boundCenterZ = 0.0f;
	float boundRadius = 1.0f;

	std::uint32_t bucketIndex = 0xFFFFFFFFu;
	std::uint32_t instanceOffset = 0u;
	std::uint32_t instanceCapacity = 0u;
	float readyTime = 0.0f;
};
static_assert(sizeof(GpuStaticModelBucket) == 32);
STATIC_ASSERT_ALIGNAS_16(GpuStaticModelBucket);

// Constant buffer layout shared byte-for-byte with `CullStatics.cs.hlsl` (`cbuffer StaticCullParams : register(b0)`).
struct alignas(16) GpuStaticCullParamsCB
{
	float frustumPlanes[6][4]{};

	float maxDistSq = 0.0f;
	float minDistSq = 0.0f;
	float projScale = 1080.0f;
	float minPixelSize = 2.0f;

	float hiZEnabled = 0.0f;
	float hiZWidth = 0.0f;
	float hiZHeight = 0.0f;
	float hiZTexelPixels = 4.0f;

	float hiZMipCount = 1.0f;
	float occlusionBias = 0.001f;
	float hiZUVScaleX = 1.0f;
	float hiZUVScaleY = 1.0f;

	std::int32_t activeGridOriginX = 0;
	std::int32_t activeGridOriginY = 0;
	std::uint32_t activeGridLength = 0u;
	std::uint32_t activeGridEnabled = 0u;

	std::uint32_t activeMaskLo = 0u;
	std::uint32_t activeMaskHi = 0u;
	std::uint32_t instanceCount = 0u;
	std::uint32_t flags = 0u; // bit 0=frustum, bit 1=reverseZ, bit 2=checkVisibilityBits, bit 3=forceFarLod

	std::uint32_t bucketCount = 0u;
	std::uint32_t modelCount = 0u;
	float farLodDistSq = 0.0f; // 0 = disabled (all instances routed to Near LOD0)
	std::uint32_t reserved = 0u;
};
static_assert(sizeof(GpuStaticCullParamsCB) == 192);
STATIC_ASSERT_ALIGNAS_16(GpuStaticCullParamsCB);

// Constant buffer bound per (submesh, tier) draw slot in `StaticObject3D.hlsl` (`cbuffer StaticDrawParams : register(b1)`).
// 100% static per submesh draw; packed at 256-byte (16 float4) stride in `submeshDrawParamsBuf_` for zero-Map D3D11.1 binding.
struct alignas(16) StaticDrawParamsCB
{
	std::uint32_t instanceOffset = 0u;
	std::uint32_t materialFlags = 0u;
	float readyTime = 0.0f;
	float alphaTestThreshold = 0.5f;

	float colorScale[4]{ 1.0f, 1.0f, 1.0f, 0.04f };          // rgb = PBR colorScale, w = specularLevel
	float roughnessParams[4]{ 1.0f, 0.0f, 0.0f, 0.5f };      // x = scale, y = offset, z = hasRmaos, w = snowCosThreshold
	float emissiveColorAndMult[4]{ 0.0f, 0.0f, 0.0f, 0.0f }; // rgb = emissiveColor (sRGB), w = emissiveMultiple
	std::int32_t instanceStep = 1;                           // +1 = Near LOD0 (forward), -1 = Far LOD1 (backward)
	std::uint32_t pad[3]{};
};
static_assert(sizeof(StaticDrawParamsCB) == 80);
STATIC_ASSERT_ALIGNAS_16(StaticDrawParamsCB);

// 256-byte (16 x float4) D3D11.1 constant-buffer slot wrapper for VSSetConstantBuffers1 / PSSetConstantBuffers1.
struct alignas(16) StaticDrawParamsSlot
{
	StaticDrawParamsCB params{};
	std::uint8_t padding[256u - sizeof(StaticDrawParamsCB)]{};
};
static_assert(sizeof(StaticDrawParamsSlot) == 256);
STATIC_ASSERT_ALIGNAS_16(StaticDrawParamsSlot);

// Per-frame weather directional snow tint/strength updated ONCE per Render() (`cbuffer StaticFrameParams : register(b3)`).
struct alignas(16) StaticFrameParamsCB
{
	float snowTintAndStr[4]{ 0.92f, 0.94f, 0.97f, 0.92f }; // rgb = directional snow tint, w = strength
};
static_assert(sizeof(StaticFrameParamsCB) == 16);
STATIC_ASSERT_ALIGNAS_16(StaticFrameParamsCB);

struct StaticObjectConfig
{
	std::uint32_t maxModels = 1024u;            // Resident spatial LRU pool cap; 0 = Unlimited (up to 4096 variants)
	std::uint32_t maxUploadsPerFrame = 4u;      // Budgeted render-thread GPU upload cap
	std::uint32_t workerThreads = 4u;           // Async background worker thread pool size (1..8)
	float targetTriangleRatio = 1.0f;           // 100% full geometry default (0.10..1.0)
	std::uint32_t maxSubmeshTriangles = 65536u; // Only simplify giant >65k-tri submeshes when ratio == 1.0
	float minStaticSpan = 128.0f;               // Minimum model bounding span (units)
	std::uint32_t maxTextureDim = 512u;         // Mip-clamp diffuse/normal/RMAOS/glow textures to cap VRAM
	bool preferAuthoredLodMesh = false;         // Full geometry default; toggleable in UI for lower VRAM
	float farLodDistance = 36000.0f;            // Distance beyond which Far LOD1 index buffer is used (0 = disabled)
	float farLodTriangleRatio = 0.25f;          // Far LOD1 triangle budget ratio (0.10..1.0)
	std::uint32_t farLodMinTriangles = 384u;    // Only generate Far LOD1 indices when LOD0 submesh has > 384 triangles
	std::filesystem::path ddcRoot = "Data\\SKSE\\Plugins\\StreamLOD\\DDC";
};

struct StaticCullDispatchInput
{
	FrustumPlanes frustum{};
	ActiveCellGrid activeCells{};
	host::HiZSnapshot hiZ{};
	ID3D11ShaderResourceView* enableVisibilitySRVOverride = nullptr; // Optional external bitset; defaults to internal
	ID3D11Buffer* perFrameCBOverride = nullptr;                      // Optional fallback FrameBuffer CB (e.g. DepthPrepass)
	Vec3 cameraPos{};
	float maxRenderDistance = 200000.0f;
	float minRenderDistance = 0.0f;
	float projScale = 1080.0f;
	float minPixelSize = 2.0f;
	float occlusionBias = 0.001f;
	bool enableFrustumCull = true;
	bool enableActiveCellCull = true;
	bool reverseZ = false;
	bool updateReadback = true; // Snapshot zero-stall 2-frame async visible count (true on primary pass, false in reflections)
	float farLodDistance = 36000.0f; // Distance beyond which instances route to Far LOD1 (0 = disabled / LOD0 everywhere)
	bool forceFarLod = false;        // Force all visible instances to Far LOD1 (e.g., water reflections)
};

enum class StaticPassKind : std::uint8_t
{
	DepthPrepass = 0,
	DeferredColor = 1,
	Reflections = 2,
};

struct StaticRenderInput
{
	StaticPassKind passKind = StaticPassKind::DeferredColor;
	bool reverseZ = false;
	ID3D11Buffer* renderParamsCB = nullptr;        // StreamLOD::RenderParamsCB (b0)
	ID3D11Buffer* cellFadeCB = nullptr;            // StreamLOD::CellFadeCB (b2)
	ID3D11Buffer* perFrameCBOverride = nullptr;    // Optional fallback FrameBuffer CB (b12)
	ID3D11SamplerState* anisoWrapSampler = nullptr; // Optional override (falls back to internal sampler)
	ID3D11SamplerState* linearSampler = nullptr;    // Optional override (falls back to internal sampler)
	ID3D11RasterizerState* rsSolid = nullptr;       // Optional override (falls back to internal CCW back-cull)
	ID3D11RasterizerState* rsDoubleSided = nullptr; // Optional override (falls back to internal cull-none)
	float snowTint[3]{ 0.92f, 0.94f, 0.97f };
	float snowStrength = 0.92f;
	float currentTimer = 0.0f;
	float fadeInSeconds = 0.35f;
	bool anyActiveCellFading = false;
	FrustumPlanes frustum{};
	bool enableFrustumCull = false;
	Vec3 cameraPos{};
	float maxRenderDistance = 0.0f;
	float projScale = 0.0f;
	float minPixelSize = 0.0f;
	float farLodDistance = 36000.0f;
	bool forceFarLod = false;
	ActiveCellGrid activeCells{};
	bool enableActiveCellCull = false;
};

struct StaticObjectStats
{
	std::uint32_t totalInstances = 0u;
	std::uint32_t totalModelsQueued = 0u;
	std::uint32_t residentModels = 0u;
	std::uint32_t residentSubmeshes = 0u;
	std::uint32_t totalTriangles = 0u;
	std::uint32_t cacheHits = 0u;
	std::uint32_t authoredLodHits = 0u;
	std::uint32_t simplifiedOnCpu = 0u;
	std::uint32_t skippedOrFailed = 0u;
	std::uint32_t uniqueTexturesResident = 0u;
	std::uint32_t pendingPrepare = 0u;
	std::uint32_t pendingUpload = 0u;
	std::uint32_t enableParentLinks = 0u;
	std::uint32_t lastVisibleInstances = 0u;
	bool visibleReadbackValid = false;

	// Camera-proximity spatial LRU streaming & texture diagnostic counters
	std::uint32_t totalWorldspaceVariants = 0u;
	std::uint32_t inRangeVariants = 0u;
	std::uint32_t activeSubmeshes = 0u;
	std::uint32_t evictedModels = 0u;
	std::uint32_t missingDiffuseTextures = 0u;
	std::uint32_t lastSubmittedDraws = 0u;
	std::uint32_t lastEmptyDrawsSkipped = 0u;
};

struct ResidentStaticSubmesh
{
	std::unique_ptr<Buffer> vertBuf;
	winrt::com_ptr<ID3D11Buffer> idxBuf;
	std::uint32_t indexCount = 0u;
	winrt::com_ptr<ID3D11Buffer> farIdxBuf;
	std::uint32_t farIndexCount = 0u;
	std::uint32_t variantId = 0xFFFFFFFFu;
	std::uint32_t bucketIndex = 0u;
	std::uint32_t instanceOffset = 0u;
	std::uint32_t instanceCapacity = 0u;
	float readyTime = 0.0f;

	winrt::com_ptr<ID3D11ShaderResourceView> diffuseSRV;
	winrt::com_ptr<ID3D11ShaderResourceView> normalSRV;
	winrt::com_ptr<ID3D11ShaderResourceView> rmaosSRV;
	winrt::com_ptr<ID3D11ShaderResourceView> glowSRV;
	std::array<float, 3> colorScale{ 1.0f, 1.0f, 1.0f };
	float specularLevel = 0.04f;
	float alphaTestThreshold = 0.5f;
	float roughnessScale = 1.0f;
	float roughnessOffset = 0.0f;
	float snowCosThreshold = 0.5f;
	std::array<float, 3> emissiveColor{ 0.0f, 0.0f, 0.0f };
	float emissiveMultiple = 0.0f;
	std::uint32_t materialFlags = StaticMeshMaterialFlags::None;
};

// Serialized DDC blob (`StreamLOD/DDC/statics/<hh>/<hash>.s3d`) storing merged full, authored, or
// QEM-simplified static submeshes including optional shared-vertex Far LOD1 indices, diffuse/normal/RMAOS/glow
// paths, and snow/emissive flags.
struct SimplifiedStaticSubmeshAsset
{
	std::string diffusePath;
	std::string normalPath;
	std::string rmaosPath;
	std::string glowPath;
	std::array<float, 3> colorScale{ 1.0f, 1.0f, 1.0f };
	float specularLevel = 0.04f;
	float alphaTestThreshold = 0.5f;
	float roughnessScale = 1.0f;
	float roughnessOffset = 0.0f;
	float snowCosThreshold = 0.5f;
	std::array<float, 3> emissiveColor{ 0.0f, 0.0f, 0.0f };
	float emissiveMultiple = 0.0f;
	std::uint32_t materialFlags = StaticMeshMaterialFlags::None;

	std::vector<NifVertex> vertices;
	std::vector<std::uint32_t> indices;
	std::vector<std::uint32_t> farIndices;
};

struct StaticMeshAssetBlob
{
	static constexpr std::uint32_t kMagic = 0x44335353u; // "SS3D"
	static constexpr std::uint32_t kVersion = 3u;

	BoundingSphere framingSphere{};
	bool isTruePbr = false;
	bool usedAuthoredLod = false;
	bool isDirectionalSnow = false;
	std::vector<SimplifiedStaticSubmeshAsset> submeshes;

	[[nodiscard]] std::vector<std::uint8_t> Serialize() const;
	[[nodiscard]] static std::optional<StaticMeshAssetBlob> Deserialize(std::span<const std::uint8_t> bytes);
};

// Milestone 3 — Self-contained GPU-instanced static object streaming LOD manager:
//   - Multi-threaded async DDC lookup / authored `_lod_0.nif` load / QEM simplification
//   - MODS -> TXST alternate texture overrides + TruePBR catalog lookup + directional snow
//   - Landmark-boosted `(placementCount * boundRadius^2)` priority streaming
//   - Deduplicated mip-clamped Diffuse + Normal + RMAOS texture cache
//   - Independent GPU culling (`CullStatics.cs.hlsl`), indirect-args finalization
//     (`FinalizeMesh3DArgs.cs.hlsl`), zero-stall 2-frame async visibility readback,
//     amortized EnableParent bitset polling, and multi-pass Depth/Deferred/Reflections rendering.
class GpuStaticObjectManager
{
public:
	~GpuStaticObjectManager();

	void SetupResources(const StaticObjectConfig& config = {});
	void ClearShaderCache();
	void Release();

	// Activates static object streaming for `worldspaceId` from `worldIndex`, applying optional BOS
	// rules, uploading all 64-byte GpuStaticInstanceData records, prioritizing landmarks first,
	// and launching the async background worker pool.
	bool BeginWorldspace(
		ID3D11Device* device,
		std::shared_ptr<const VirtualFileSystem> vfs,
		std::shared_ptr<const TruePbrCatalog> pbrCatalog,
		const WorldIndex& worldIndex,
		WorldspaceId worldspaceId,
		const StaticObjectConfig& config,
		const BosWorldspaceEvaluator* bosEval = nullptr,
		BosApplyStats* outBosStats = nullptr);

	// Alternative overload accepting pre-built GpuStaticInstanceData directly (no internal EnableParent polling).
	bool BeginWorldspaceInstances(
		ID3D11Device* device,
		std::shared_ptr<const VirtualFileSystem> vfs,
		std::shared_ptr<const TruePbrCatalog> pbrCatalog,
		const std::vector<IndexedBaseModel>& allModels,
		const std::vector<StaticModelExtra>& staticExtras,
		const std::unordered_map<FormId, IndexedTextureSet>& textureSets,
		std::span<const GpuStaticInstanceData> instances,
		const StaticObjectConfig& config);

	// Runs camera-proximity spatial streaming + LRU eviction, drains budgeted ready static
	// model uploads on the render thread, updates GPU bucket/submesh descriptors, and runs
	// amortized EnableParent visibility polling.
	bool Tick(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		const Vec3& cameraPos,
		float maxRenderDistance,
		float currentTimer,
		std::uint32_t maxUploadsThisFrame = 0u);

	// Backward-compatible overload reusing the last known camera position and render distance.
	bool Tick(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		float currentTimer,
		std::uint32_t maxUploadsThisFrame = 0u);

	// Polls runtime EnableParent quest/state visibility for static refs with XESP links.
	void UpdateEnableParentBitset(ID3D11DeviceContext* ctx, bool forceAll = false);

	// Dispatches `CullStatics.cs.hlsl`, finalizes indirect args via `FinalizeMesh3DArgs.cs.hlsl`,
	// and optionally updates the zero-stall 2-frame async visible-instance readback ring.
	bool DispatchCullAndFinalize(ID3D11DeviceContext* ctx, const StaticCullDispatchInput& input);

	// Renders all resident static submeshes via `StaticObject3D.hlsl` + DrawIndexedInstancedIndirect.
	// Expects the caller to have already bound render targets, depth/blend state, viewport, and
	// updated RenderParamsCB (b0) + CellFadeCB (b2).
	bool Render(ID3D11DeviceContext* ctx, const StaticRenderInput& input);

	[[nodiscard]] bool IsReady() const noexcept
	{
		return initialized_ && instanceCount_ > 0u && bucketCapacity_ > 0u &&
		       instancesBuf_ && bucketsBuf_ && visibleIndicesBuf_ && modelCountsBuf_;
	}
	[[nodiscard]] std::uint32_t GetInstanceCount() const noexcept { return instanceCount_; }
	[[nodiscard]] std::uint32_t GetResidentModelCount() const noexcept
	{
		return residentModels_.load(std::memory_order_relaxed);
	}
	[[nodiscard]] std::uint32_t GetBucketCapacity() const noexcept { return bucketCapacity_; }
	[[nodiscard]] std::uint32_t GetLastVisibleInstanceCount() const noexcept
	{
		return lastVisibleInstances_.load(std::memory_order_relaxed);
	}
	[[nodiscard]] bool IsVisibleReadbackValid() const noexcept
	{
		return visibleReadbackValid_.load(std::memory_order_relaxed);
	}
	[[nodiscard]] ID3D11ShaderResourceView* GetInstancesSRV() const noexcept
	{
		return instancesBuf_ ? instancesBuf_->srv.get() : nullptr;
	}
	[[nodiscard]] ID3D11ShaderResourceView* GetBucketsSRV() const noexcept
	{
		return bucketsBuf_ ? bucketsBuf_->srv.get() : nullptr;
	}
	[[nodiscard]] ID3D11ShaderResourceView* GetVisibleIndicesSRV() const noexcept
	{
		return visibleIndicesBuf_ ? visibleIndicesBuf_->srv.get() : nullptr;
	}
	[[nodiscard]] ID3D11Buffer* GetIndirectArgsBuffer() const noexcept
	{
		return indirectArgsBuf_ ? indirectArgsBuf_->resource.get() : nullptr;
	}
	[[nodiscard]] const std::vector<ResidentStaticSubmesh>& GetResidentSubmeshes() const noexcept
	{
		return residentSubmeshes_;
	}
	[[nodiscard]] StaticObjectStats GetStats() const;

private:
	static constexpr std::uint32_t kReadbackRingSize = 3u;
	static constexpr std::uint32_t kInvalidBucketIndex = 0xFFFFFFFFu;
	static constexpr std::uint32_t kInvalidVariantId = 0xFFFFFFFFu;

	enum class VariantResidency : std::uint8_t
	{
		NotLoaded = 0,
		Queued = 1,
		Resident = 2,
		Failed = 3,
	};

	struct StaticVariantRecord
	{
		std::uint32_t variantId = 0u;
		std::string modelPath;
		StaticModelExtra extra;
		std::vector<std::uint32_t> targetModelIndices;
		float approxBoundRadius = 128.0f;
		float maxInstanceScale = 1.0f;
		float maxWorldReach = 128.0f;
		float maxBoundRadius = 128.0f; // Exact conservative upper bound on GPU framingSphere.radius * scale
		Aabb worldBox{ { 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f } };
		bool worldBoxValid = false;
		std::uint32_t firstCluster = 0u;
		std::uint32_t clusterCount = 0u;
		std::uint32_t placementCount = 0u;
		std::uint32_t desiredCapacity = 4u;
		bool hasDistantLod = false;

		// Render-thread spatial LRU tracking & conservative in-range AABB
		VariantResidency state = VariantResidency::NotLoaded;
		std::uint64_t lastNearFrame = 0u;
		float lastDistCellsSq = 1e30f;
		double lastPriority = 0.0;
		std::int32_t inRangeMinCellX = 0;
		std::int32_t inRangeMaxCellX = -1;
		std::int32_t inRangeMinCellY = 0;
		std::int32_t inRangeMaxCellY = -1;
		Aabb inRangeBox{ { 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f } };
		bool inRangeBoxValid = false;

		// Active GPU pool allocation (valid iff state == VariantResidency::Resident)
		std::uint32_t bucketIndex = kInvalidBucketIndex;
		std::uint32_t instanceOffset = 0u;
		std::uint32_t instanceCapacity = 0u;
		std::uint32_t triangleCount = 0u;
		float readyTime = 0.0f;
		std::uint64_t uploadRenderFrame = 0u;
		std::vector<std::uint32_t> submeshSlots;
	};

	// Tight per-variant 2x2-cell (8192u x 8192u) spatial cluster AABB for zero-lag CPU frustum,
	// active-cell, Near/Far tier, and projected pixel-size pre-culling.
	struct VariantCluster
	{
		Aabb box{ { 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f } };
		std::int16_t minCellX = 0;
		std::int16_t maxCellX = -1;
		std::int16_t minCellY = 0;
		std::int16_t maxCellY = -1;
	};
	static_assert(sizeof(VariantCluster) == 32);

	struct BucketReadbackMeta
	{
		bool written = false;
		std::uint32_t counterCount = 0u;
		std::uint64_t cullConfigHash = 0u;
		Vec3 camPos{ 0.0f, 0.0f, 0.0f };
		FrustumPlanes frustum{};
		ActiveCellGrid activeCells{};
	};

	struct SpatialCellEntry
	{
		std::int32_t cellX = 0;
		std::int32_t cellY = 0;
		std::uint32_t firstVariant = 0u;
		std::uint32_t variantCount = 0u;
	};

	struct FreeVisibleSpan
	{
		std::uint32_t offset = 0u;
		std::uint32_t count = 0u;
	};

	struct alignas(16) SubmeshArgDesc
	{
		std::uint32_t bucketIndex = 0u;
		std::uint32_t indexCount = 0u;
		std::uint32_t instanceCapacity = 0u;
		std::uint32_t reserved = 0u;
	};
	STATIC_ASSERT_ALIGNAS_16(SubmeshArgDesc);

	struct alignas(16) FinalizeParamsCB
	{
		std::uint32_t submeshCount = 0u;
		std::uint32_t pad[3]{};
	};
	STATIC_ASSERT_ALIGNAS_16(FinalizeParamsCB);

	struct StaticEnableParentLink
	{
		std::uint32_t instanceIndex = 0u;
		FormId refFormId = kInvalidFormId;
		FormId enableParentFormId = kInvalidFormId;
		bool opposite = false;
		bool initiallyDisabled = false;
	};

	struct PrepareJob
	{
		std::uint64_t generation = 0u;
		std::uint32_t variantId = 0u;
		double priority = 0.0;
		std::string modelPath;
		StaticModelExtra extra;
	};

	struct SubmeshTexturePayload
	{
		std::string diffusePath;
		std::string normalPath;
		std::string rmaosPath;
		std::string glowPath;
		std::vector<std::uint8_t> diffuseDds;
		std::vector<std::uint8_t> normalDds;
		std::vector<std::uint8_t> rmaosDds;
		std::vector<std::uint8_t> glowDds;
	};

	struct ReadyUploadJob
	{
		std::uint64_t generation = 0u;
		std::uint32_t variantId = 0u;
		std::string modelPath;
		StaticMeshAssetBlob blob;
		std::vector<SubmeshTexturePayload> textures;
		bool fromCache = false;
		bool usedAuthoredLod = false;
	};

	struct FailedPrepareJob
	{
		std::uint64_t generation = 0u;
		std::uint32_t variantId = 0u;
	};

	void StopWorkers();
	void WorkerLoop(std::stop_token st);
	void ProcessPrepareJob(PrepareJob&& job);
	void PushFailedJob(std::uint64_t generation, std::uint32_t variantId);

	bool BeginWorldspaceCommon(
		ID3D11Device* device,
		std::shared_ptr<const VirtualFileSystem> vfs,
		std::shared_ptr<const TruePbrCatalog> pbrCatalog,
		const std::vector<IndexedBaseModel>& allModels,
		const std::vector<StaticModelExtra>& staticExtras,
		const std::unordered_map<FormId, IndexedTextureSet>& textureSets,
		std::span<const GpuStaticInstanceData> instances,
		std::vector<StaticEnableParentLink> enableParentLinks,
		const StaticObjectConfig& config);

	bool AllocatePerWorldspaceBuffers(
		ID3D11Device* device,
		std::span<const GpuStaticInstanceData> instances,
		std::uint32_t modelCount,
		std::uint32_t bucketCount,
		std::uint32_t totalVisibleCapacity,
		bool allocateVisibilityBits);
	bool GrowVisibleIndicesBuffer(ID3D11Device* device, std::uint32_t newCapacity);
	bool EnsureSubmeshArgsBuffers(ID3D11Device* device, std::uint32_t neededDrawSlots);
	bool EnsureSubmeshDrawParamsBuffer(ID3D11Device* device, std::uint32_t neededDrawSlots);
	void UploadBucketsBuffer(ID3D11DeviceContext* ctx);
	void UploadSubmeshDescsBuffer(ID3D11DeviceContext* ctx);
	void UploadSubmeshDrawParamsBuffer(ID3D11DeviceContext* ctx);

	void UpdateSpatialResidency(const Vec3& cameraPos, float maxRenderDistance);
	void EnqueueInRangeVariants();
	bool EvictOneVariantFor(const StaticVariantRecord& incoming);
	void EvictVariantById(std::uint32_t variantId);
	void RebuildActiveSubmeshList();

	bool AllocateVisibleRange(ID3D11Device* device, std::uint32_t needed, std::uint32_t& outOffset);
	void FreeVisibleRange(std::uint32_t offset, std::uint32_t count);
	void CompactVisibleRanges();

	bool UploadReadyModel(ID3D11Device* device, const ReadyUploadJob& job, float currentTimer);
	bool FinalizeIndirectArgs(ID3D11DeviceContext* ctx);
	void UpdateVisibilityReadback(
		ID3D11DeviceContext* ctx,
		const StaticCullDispatchInput& input,
		const Vec3& camPos,
		std::uint64_t cullConfigHash);

	winrt::com_ptr<ID3D11ShaderResourceView> AcquireOrUploadTexture(
		ID3D11Device* device,
		const std::string& normPath,
		std::span<const std::uint8_t> ddsBytes,
		std::uint32_t maxDim);

	void ClearPixelShaderCache();
	ID3D11ComputeShader* GetCullCS(bool reverseZ);
	ID3D11ComputeShader* GetFinalizeCS();
	ID3D11VertexShader* GetStaticVS();
	ID3D11PixelShader* GetStaticPS(bool deferredPass, bool reverseZ);
	ID3D11PixelShader* GetStaticDepthPS(bool reverseZ);

	StaticObjectConfig config_{};
	std::unique_ptr<DiskCache> diskCache_;
	std::shared_ptr<const VirtualFileSystem> vfs_;
	std::shared_ptr<const TruePbrCatalog> pbrCatalog_;
	std::shared_ptr<const std::unordered_map<FormId, IndexedTextureSet>> textureSets_;

	bool initialized_ = false;
	bool constantBufferOffsettingSupported_ = false;
	bool warnedDrawParamsBufFail_ = false;
	std::uint32_t instanceCount_ = 0u;
	std::uint32_t modelCount_ = 0u;
	std::uint32_t effectiveMaxModels_ = 1024u;
	std::uint32_t bucketCapacity_ = 0u;
	std::uint32_t visiblePoolCapacity_ = 0u;
	std::uint32_t submeshArgsCapacity_ = 0u;
	std::uint32_t submeshDrawParamsCapacity_ = 0u;
	std::uint32_t activeSubmeshCount_ = 0u;
	bool bucketsDirty_ = false;
	bool submeshDescsDirty_ = false;
	bool submeshDrawParamsDirty_ = false;
	bool activeSubmeshesDirty_ = false;

	// Complete worldspace variant table + lightweight sorted cell->variant spatial index
	std::vector<StaticVariantRecord> variants_;
	std::vector<VariantCluster> variantClusters_;
	std::vector<SpatialCellEntry> spatialCells_;
	std::vector<std::uint32_t> cellVariantIds_;
	std::vector<std::uint32_t> inRangeIds_;
	std::vector<std::uint32_t> residentVariantIds_;
	std::array<std::vector<std::uint32_t>, 4> drawBuckets_;

	// Reusable bucket & visible-indices pool allocators (render-thread owned)
	std::vector<std::uint32_t> freeBuckets_;
	std::vector<FreeVisibleSpan> freeVisibleSpans_;

	// Camera spatial scan tracking
	std::uint64_t tickFrame_ = 0u;
	std::uint64_t lastSpatialScanFrame_ = 0u;
	bool hasScannedCamera_ = false;
	bool hasMoreInRangeToLoad_ = false;
	std::int32_t lastCamCellX_ = 0;
	std::int32_t lastCamCellY_ = 0;
	Vec3 lastCameraPos_{ 0.0f, 0.0f, 0.0f };
	float lastMaxRenderDistance_ = 200000.0f;
	float lastScanMaxRenderDist_ = 0.0f;

	// GPU buffers for static instance culling, indirect dispatch, and zero-stall readback
	std::unique_ptr<Buffer> instancesBuf_;
	std::vector<GpuStaticModelBucket> bucketsCPU_;
	std::unique_ptr<Buffer> bucketsBuf_;
	std::unique_ptr<Buffer> visibleIndicesBuf_;
	std::unique_ptr<Buffer> modelCountsBuf_;
	std::unique_ptr<Buffer> totalVisibleBuf_;
	std::vector<SubmeshArgDesc> submeshDescsCPU_;
	std::unique_ptr<Buffer> submeshDescsBuf_;
	std::unique_ptr<Buffer> indirectArgsBuf_;
	std::vector<StaticDrawParamsSlot> submeshDrawParamsCPU_;
	winrt::com_ptr<ID3D11Buffer> submeshDrawParamsBuf_;

	std::unique_ptr<ConstantBuffer> staticCullParamsCB_;
	std::unique_ptr<ConstantBuffer> staticDrawParamsCB_;
	std::unique_ptr<ConstantBuffer> staticFrameParamsCB_;
	std::unique_ptr<ConstantBuffer> finalizeParamsCB_;

	// Zero-stall 2-frame latency async visibility readback ring (3 x 4-byte total + 3 x per-bucket Near/Far counts)
	std::array<winrt::com_ptr<ID3D11Buffer>, kReadbackRingSize> readbackStaging_{};
	std::array<bool, kReadbackRingSize> readbackWritten_{};
	std::array<winrt::com_ptr<ID3D11Buffer>, kReadbackRingSize> bucketReadbackStaging_{};
	std::array<BucketReadbackMeta, kReadbackRingSize> bucketReadbackMeta_{};
	std::vector<std::uint8_t> bucketZeroStreak_;
	std::uint32_t readbackRingIdx_ = 0u;
	std::uint64_t lastPrimaryCullConfigHash_ = 0u;
	std::uint64_t lastReadbackConfigHash_ = 0u;
	Vec3 lastReadbackCamPos_{ 0.0f, 0.0f, 0.0f };
	FrustumPlanes lastReadbackFrustum_{};
	ActiveCellGrid lastReadbackActiveCells_{};
	bool bucketZeroCacheValid_ = false;
	std::uint64_t enableParentRevision_ = 0u;
	std::uint64_t renderFrame_ = 0u;

	// Runtime EnableParent visibility bitset for static refs
	std::vector<StaticEnableParentLink> enableParentLinks_;
	std::vector<std::uint32_t> visibilityBitsCPU_;
	std::unique_ptr<Buffer> visibilityBitsBuf_;
	std::size_t enableParentPollCursor_ = 0u;
	bool enableParentNeedsInitialSync_ = false;

	// Shaders (lazily compiled via Util::CompileShader; released on ClearShaderCache/Release)
	ID3D11ComputeShader* cullCSStandardZ_ = nullptr;
	ID3D11ComputeShader* cullCSReverseZ_ = nullptr;
	ID3D11ComputeShader* finalizeCS_ = nullptr;
	ID3D11VertexShader* staticVS_ = nullptr;
	ID3D11PixelShader* staticPSDeferred_ = nullptr;
	ID3D11PixelShader* staticPSForward_ = nullptr;
	ID3D11PixelShader* staticPSDepth_ = nullptr;
	bool cachedPSReverseZ_ = false;

	// Internal fallback pipeline states & textures
	winrt::com_ptr<ID3D11RasterizerState> rsStateSolid_;
	winrt::com_ptr<ID3D11RasterizerState> rsStateDoubleSided_;
	winrt::com_ptr<ID3D11SamplerState> anisoWrapSampler_;
	winrt::com_ptr<ID3D11SamplerState> linearSampler_;
	winrt::com_ptr<ID3D11ShaderResourceView> fallbackDiffuseSRV_; // Neutral mid-grey 0x808080
	winrt::com_ptr<ID3D11ShaderResourceView> fallbackFlatNormalSRV_;
	winrt::com_ptr<ID3D11ShaderResourceView> fallbackBlackSRV_; // Black 0x000000 for unused Glow/RMAOS

	// Resident static submeshes & deduplicated GPU texture cache (kept warm across worldspace reloads)
	std::vector<ResidentStaticSubmesh> residentSubmeshes_;
	std::unordered_map<std::string, winrt::com_ptr<ID3D11ShaderResourceView>> textureCache_;
	std::unordered_set<std::string> loggedMissingDiffuses_;

	// Thread-safe known/in-flight texture sets so workers avoid reading duplicate DDS bytes
	mutable std::mutex texSeenMutex_;
	std::unordered_set<std::string> knownTextures_;
	std::unordered_set<std::string> inflightTextures_;

	// Multi-threaded async worker pool & queues
	mutable std::mutex queueMutex_;
	std::condition_variable_any queueCv_;
	std::deque<PrepareJob> prepareQueue_;
	std::deque<ReadyUploadJob> uploadQueue_;
	std::vector<FailedPrepareJob> failedQueue_;
	std::vector<std::jthread> workers_;
	std::atomic<std::uint64_t> generation_{ 0u };

	// Runtime stats
	std::atomic<std::uint32_t> totalModelsQueued_{ 0u };
	std::atomic<std::uint32_t> residentModels_{ 0u };
	std::atomic<std::uint32_t> totalTriangles_{ 0u };
	std::atomic<std::uint32_t> cacheHits_{ 0u };
	std::atomic<std::uint32_t> authoredLodHits_{ 0u };
	std::atomic<std::uint32_t> simplifiedOnCpu_{ 0u };
	std::atomic<std::uint32_t> skippedOrFailed_{ 0u };
	std::atomic<std::uint32_t> lastVisibleInstances_{ 0u };
	std::atomic<bool> visibleReadbackValid_{ false };
	std::atomic<std::uint32_t> inRangeVariants_{ 0u };
	std::atomic<std::uint32_t> evictedModels_{ 0u };
	std::atomic<std::uint32_t> missingDiffuseTextures_{ 0u };
	std::atomic<std::uint32_t> lastSubmittedDraws_{ 0u };
	std::atomic<std::uint32_t> lastEmptyDrawsSkipped_{ 0u };
	std::atomic<bool> warnedDdcWriteFail_{ false };
};

} // namespace streamlod::adapter
