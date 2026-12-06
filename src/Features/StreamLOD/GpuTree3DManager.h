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
#include "streamlod/TreeMeshCacheFormat.h"
#include "streamlod/Types.h"
#include "streamlod/WorldIndex.h"

namespace streamlod::adapter
{
// Per-model GPU 3D bucket descriptor uploaded to `StructuredBuffer<GpuTree3DModelBucket>`.
// Byte layout MUST match `adapter/Shaders/StreamLOD/Common.hlsli`.
struct alignas(16) GpuTree3DModelBucket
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
STATIC_ASSERT_ALIGNAS_16(GpuTree3DModelBucket);

// Constant buffer updated per submesh draw in `Tree3D.hlsl` (`cbuffer Tree3DDrawParams : register(b1)`).
struct alignas(16) Tree3DDrawParamsCB
{
	std::uint32_t instanceOffset = 0u;
	std::uint32_t materialFlags = 0u;
	float readyTime = 0.0f;
	float alphaTestThreshold = 0.5f;

	float colorScale[4]{ 1.0f, 1.0f, 1.0f, 1.0f }; // rgb = PBR colorScale, w = unused
	float roughnessParams[4]{ 1.0f, 0.0f, 0.0f, 0.0f }; // x = scale, y = offset, z = hasRmaos (0/1), w = unused
};
static_assert(sizeof(Tree3DDrawParamsCB) == 48u, "Tree3DDrawParamsCB must be 48 bytes (3 x float4)");
STATIC_ASSERT_ALIGNAS_16(Tree3DDrawParamsCB);

struct Tree3DRenderInput
{
	bool isDepthPrepass = false;
	ID3D11VertexShader* vs = nullptr;
	ID3D11PixelShader* ps = nullptr; // Alpha-tested depth PS or color PS
	ID3D11Buffer* renderParamsCB = nullptr; // b0
	ID3D11Buffer* cellFadeCB = nullptr;     // b2
	ID3D11Buffer* perFrameCB = nullptr;     // b12
	ID3D11ShaderResourceView* instancesSRV = nullptr;
	ID3D11ShaderResourceView* impostorMetaSRV = nullptr;
	ID3D11SamplerState* anisoWrapSampler = nullptr;
	ID3D11SamplerState* linearSampler = nullptr;
	ID3D11RasterizerState* rsSolid = nullptr;
	ID3D11RasterizerState* rsDoubleSided = nullptr;
	float currentTimer = 0.0f;
	float fadeInSeconds = 0.35f;
	bool anyActiveCellFading = false;
	bool crossFadeActive = false;
	FrustumPlanes frustum{};
	bool enableFrustumCull = false;
	Vec3 cameraPos{};
	float max3DDistance = 0.0f;
};

struct Tree3DConfig
{
	std::uint32_t maxModels = 96u;            // Top N most-placed worldspace tree species
	std::uint32_t maxUploadsPerFrame = 4u;    // Budgeted render-thread GPU upload cap
	float targetTriangleRatio = 0.35f;        // QEM simplification target ratio (0.15..1.0)
	float minTreeSpan = 200.0f;               // Skip tiny <200u flora/shrubs
	std::uint32_t maxFoliageTexDim = 1024u;   // Mip-clamp foliage diffuse textures to cap VRAM
	std::uint32_t maxBarkTexDim = 512u;       // Mip-clamp opaque bark/RMAOS textures
	std::filesystem::path ddcRoot = "Data\\SKSE\\Plugins\\StreamLOD\\DDC";
};

struct Tree3DStats
{
	std::uint32_t totalModelsQueued = 0u;
	std::uint32_t residentModels = 0u;
	std::uint32_t residentSubmeshes = 0u;
	std::uint32_t totalTriangles = 0u;
	std::uint32_t cacheHits = 0u;
	std::uint32_t simplifiedOnCpu = 0u;
	std::uint32_t skippedSmallOrEmpty = 0u;
	std::uint32_t uniqueTexturesResident = 0u;
	std::uint32_t pendingPrepare = 0u;
	std::uint32_t pendingUpload = 0u;
	std::uint32_t lastSubmittedDraws = 0u;
};

struct ResidentTree3DSubmesh
{
	std::unique_ptr<Buffer> vertBuf;
	winrt::com_ptr<ID3D11Buffer> idxBuf;
	std::uint32_t indexCount = 0u;
	std::uint32_t bucketIndex = 0u;
	std::uint32_t instanceOffset = 0u;
	std::uint32_t instanceCapacity = 0u;
	float readyTime = 0.0f;

	winrt::com_ptr<ID3D11ShaderResourceView> diffuseSRV;
	winrt::com_ptr<ID3D11ShaderResourceView> rmaosSRV;
	std::array<float, 3> colorScale{ 1.0f, 1.0f, 1.0f };
	float alphaTestThreshold = 0.5f;
	float roughnessScale = 1.0f;
	float roughnessOffset = 0.0f;
	std::uint32_t materialFlags = 0u;
};

// Milestone 1b — Budgeted async 3D tree mesh simplifier, DDC cache (`trees3d/<hash>.m3d`),
// deduplicated mip-clamped DDS texture cache, and GPU-driven multi-bucket indirect draw manager.
class GpuTree3DManager
{
public:
	~GpuTree3DManager();

	void SetupResources(const Tree3DConfig& config = {});
	void ClearShaderCache();
	void Release();
	void PauseForCacheClear();

	// Starts async DDC lookup / QEM simplification / GPU upload for the top N unique tree
	// models in the active worldspace (expected sorted by descending placement count).
	// Passing `instances` (or calling `SetInstanceBounds` afterward) enables per-bucket CPU
	// frustum & max3DDistance AABB culling in `Render()`.
	bool BeginWorldspaceModels(
		ID3D11Device* device,
		std::shared_ptr<const VirtualFileSystem> vfs,
		std::shared_ptr<const TruePbrCatalog> pbrCatalog,
		const std::vector<IndexedBaseModel>& allModels,
		const std::vector<std::uint32_t>& activeModelIndices,
		const std::unordered_map<std::uint32_t, std::uint32_t>& modelPlacementCounts,
		const Tree3DConfig& config,
		std::span<const GpuInstanceData> instances = {});

	// Computes tight world-space placement AABBs per bucket for CPU frustum & distance culling in Render().
	void SetInstanceBounds(std::span<const GpuInstanceData> instances);

	// Drains budgeted ready 3D model uploads on the render thread and updates GPU metadata buffers.
	bool Tick(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		float currentTimer,
		std::uint32_t maxUploadsThisFrame);

	// Dispatches FinalizeMesh3DArgs.cs.hlsl after CullInstances.cs.hlsl so every resident
	// submesh indirect-args slot receives its clamped visible instance count on the GPU.
	bool FinalizeIndirectArgs(ID3D11DeviceContext* ctx);

	// Self-contained high-speed indirect renderer using D3D11.1 CB1 offsetting (zero per-frame Map),
	// NullPS double-speed Z-only depth prepass for opaque trunks, state-sorted draws, and CPU
	// per-bucket frustum + max3DDistance AABB culling.
	bool Render(ID3D11DeviceContext* ctx, const Tree3DRenderInput& input);

	[[nodiscard]] bool IsReady() const noexcept
	{
		return initialized_ && bucketCapacity_ > 0u && bucketsBuf_ && visibleIndicesBuf_ && modelCountsBuf_;
	}
	[[nodiscard]] std::uint32_t GetResidentModelCount() const noexcept
	{
		return residentModels_.load(std::memory_order_relaxed);
	}
	[[nodiscard]] std::uint32_t GetBucketCapacity() const noexcept { return bucketCapacity_; }
	[[nodiscard]] ID3D11ShaderResourceView* GetBucketsSRV() const noexcept
	{
		return bucketsBuf_ ? bucketsBuf_->srv.get() : nullptr;
	}
	[[nodiscard]] ID3D11ShaderResourceView* GetVisibleIndicesSRV() const noexcept
	{
		return visibleIndicesBuf_ ? visibleIndicesBuf_->srv.get() : nullptr;
	}
	[[nodiscard]] ID3D11UnorderedAccessView* GetVisibleIndicesUAV() const noexcept
	{
		return visibleIndicesBuf_ ? visibleIndicesBuf_->uav.get() : nullptr;
	}
	[[nodiscard]] ID3D11UnorderedAccessView* GetModelCountsUAV() const noexcept
	{
		return modelCountsBuf_ ? modelCountsBuf_->uav.get() : nullptr;
	}
	[[nodiscard]] ID3D11Buffer* GetModelCountsBuffer() const noexcept
	{
		return modelCountsBuf_ ? modelCountsBuf_->resource.get() : nullptr;
	}
	[[nodiscard]] ID3D11Buffer* GetIndirectArgsBuffer() const noexcept
	{
		return indirectArgsBuf_ ? indirectArgsBuf_->resource.get() : nullptr;
	}
	[[nodiscard]] ID3D11ShaderResourceView* GetFallbackWhiteSRV() const noexcept
	{
		return fallbackWhiteSRV_.get();
	}
	[[nodiscard]] const std::vector<ResidentTree3DSubmesh>& GetResidentSubmeshes() const noexcept
	{
		return residentSubmeshes_;
	}
	[[nodiscard]] Tree3DStats GetStats() const;

private:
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

	struct alignas(16) PaddedTree3DDrawParamsSlot
	{
		Tree3DDrawParamsCB cb{};
		std::uint8_t pad[256u - sizeof(Tree3DDrawParamsCB)]{};
	};
	static_assert(sizeof(PaddedTree3DDrawParamsSlot) == 256u, "D3D11.1 CB1 offset requires 256-byte stride");

	struct BucketWorldBounds
	{
		Aabb rawPosAabb{};
		float minScale = 1.0f;
		float maxScale = 1.0f;
		float fallbackPad = 512.0f;
		bool hasInstances = false;

		BoundingSphere localSphere{};
		bool hasLocalSphere = false;

		Aabb worldAabb{};
		bool valid = false;
	};

	struct PrepareJob
	{
		std::uint64_t generation = 0u;
		std::uint32_t bucketIndex = 0u;
		std::uint32_t instanceOffset = 0u;
		std::uint32_t instanceCapacity = 0u;
		std::string modelPath;
		std::vector<std::uint32_t> targetModelIndices;
	};

	struct SubmeshTexturePayload
	{
		std::string diffusePath;
		std::string rmaosPath;
		std::vector<std::uint8_t> diffuseDds;
		std::vector<std::uint8_t> rmaosDds;
	};

	struct ReadyUploadJob
	{
		std::uint64_t generation = 0u;
		std::uint32_t bucketIndex = 0u;
		std::uint32_t instanceOffset = 0u;
		std::uint32_t instanceCapacity = 0u;
		std::vector<std::uint32_t> targetModelIndices;
		TreeMeshAssetBlob blob;
		std::vector<SubmeshTexturePayload> textures;
		bool fromCache = false;
	};

	void StopWorker();
	void WorkerLoop(std::stop_token st);
	void ProcessPrepareJob(PrepareJob&& job);

	bool AllocatePerWorldspaceBuffers(ID3D11Device* device, std::uint32_t modelCount, std::uint32_t bucketCount, std::uint32_t totalVisibleCapacity);
	bool EnsureSubmeshArgsBuffers(ID3D11Device* device, std::uint32_t neededSubmeshes);
	bool EnsureSubmeshDrawParamsBuffer(ID3D11Device* device, std::uint32_t neededSubmeshes);
	void UploadBucketsBuffer(ID3D11DeviceContext* ctx);
	void UploadSubmeshDescsBuffer(ID3D11DeviceContext* ctx);
	void UploadSubmeshDrawParamsBuffer(ID3D11DeviceContext* ctx);
	void RebuildSortedSubmeshOrder();
	static void RecomputeBucketWorldAabb(BucketWorldBounds& bounds) noexcept;
	bool UploadReadyModel(ID3D11Device* device, const ReadyUploadJob& job, float currentTimer);

	winrt::com_ptr<ID3D11ShaderResourceView> AcquireOrUploadTexture(
		ID3D11Device* device,
		const std::string& normPath,
		std::span<const std::uint8_t> ddsBytes,
		std::uint32_t maxDim);

	ID3D11ComputeShader* GetFinalizeCS();

	Tree3DConfig config_{};
	std::unique_ptr<DiskCache> diskCache_;
	std::shared_ptr<const VirtualFileSystem> vfs_;
	std::shared_ptr<const TruePbrCatalog> pbrCatalog_;

	bool initialized_ = false;
	bool cbOffsettingSupported_ = false;
	std::uint32_t bucketCapacity_ = 0u;
	std::uint32_t submeshArgsCapacity_ = 0u;
	std::uint32_t submeshDrawParamsCapacity_ = 0u;
	bool bucketsDirty_ = false;
	bool submeshDescsDirty_ = false;
	bool submeshDrawParamsDirty_ = false;
	bool sortedSubmeshOrderDirty_ = false;

	// GPU buffers for culling & indirect draw dispatch
	std::vector<GpuTree3DModelBucket> bucketsCPU_;
	std::unique_ptr<Buffer> bucketsBuf_;
	std::unique_ptr<Buffer> visibleIndicesBuf_;
	std::unique_ptr<Buffer> modelCountsBuf_;
	std::vector<SubmeshArgDesc> submeshDescsCPU_;
	std::unique_ptr<Buffer> submeshDescsBuf_;
	std::unique_ptr<Buffer> indirectArgsBuf_;
	std::unique_ptr<ConstantBuffer> finalizeParamsCB_;
	ID3D11ComputeShader* finalizeCS_ = nullptr;

	// Packed 256-byte-aligned static CB1 table for zero-Map D3D11.1 rendering (+ dynamic fallback)
	std::vector<PaddedTree3DDrawParamsSlot> submeshDrawParamsCPU_;
	winrt::com_ptr<ID3D11Buffer> submeshDrawParamsBuf_;
	std::unique_ptr<ConstantBuffer> fallbackDrawParamsCB_;

	// Pre-sorted draw order (alphaTest, doubleSided, textures) & per-bucket world AABBs for CPU culling
	std::vector<std::uint32_t> sortedSubmeshOrder_;
	std::vector<std::uint32_t> modelToBucket_;
	std::vector<BucketWorldBounds> bucketBounds_;
	std::vector<std::uint8_t> bucketVisibleScratch_;

	// Resident 3D tree submeshes & deduplicated GPU textures
	std::vector<ResidentTree3DSubmesh> residentSubmeshes_;
	std::unordered_map<std::string, winrt::com_ptr<ID3D11ShaderResourceView>> textureCache_;
	winrt::com_ptr<ID3D11ShaderResourceView> fallbackWhiteSRV_;

	// Thread-safe known/in-flight texture sets so worker avoids reading duplicate DDS bytes
	mutable std::mutex texSeenMutex_;
	std::unordered_set<std::string> knownTextures_;
	std::unordered_set<std::string> inflightTextures_;

	// Async worker thread & queues
	mutable std::mutex queueMutex_;
	std::condition_variable_any queueCv_;
	std::deque<PrepareJob> prepareQueue_;
	std::deque<ReadyUploadJob> uploadQueue_;
	std::jthread worker_;
	std::atomic<std::uint64_t> generation_{ 0u };

	std::atomic<std::uint32_t> totalModelsQueued_{ 0u };
	std::atomic<std::uint32_t> residentModels_{ 0u };
	std::atomic<std::uint32_t> totalTriangles_{ 0u };
	std::atomic<std::uint32_t> cacheHits_{ 0u };
	std::atomic<std::uint32_t> simplifiedOnCpu_{ 0u };
	std::atomic<std::uint32_t> skippedSmall_{ 0u };
	std::atomic<std::uint32_t> lastSubmittedDraws_{ 0u };
	std::atomic<bool> warnedDdcWriteFail_{ false };
};

} // namespace streamlod::adapter
