#pragma once

#include <d3d11.h>
#include <winrt/base.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "HostBridge.h"
#include "streamlod/BsaArchive.h"
#include "streamlod/DiskCache.h"
#include "streamlod/ImpostorCacheFormat.h"
#include "streamlod/NifLoader.h"
#include "streamlod/PbrCatalog.h"
#include "streamlod/Types.h"
#include "streamlod/WorldIndex.h"

namespace streamlod::adapter
{
// Per-model GPU impostor descriptor uploaded to `StructuredBuffer<GpuImpostorModelMeta>`.
// Byte layout MUST match `adapter/Shaders/StreamLOD/Common.hlsli`.
struct alignas(16) GpuImpostorModelMeta
{
	float boundCenterX = 0.0f;
	float boundCenterY = 0.0f;
	float boundCenterZ = 0.0f;
	float boundRadius = 1.0f;

	std::uint32_t sliceIndex = 0u;
	std::uint32_t gridDim = 8u;
	float readyTime = 0.0f; // SharedData::Timer when slice became resident
	std::uint32_t flags = 0u; // bit 0 = ready, bit 1 = truePbr
};
STATIC_ASSERT_ALIGNAS_16(GpuImpostorModelMeta);

struct ImpostorBakeConfig
{
	std::uint32_t gridDim = 8u;           // 8x8 (Balanced) or 12x12 (High) upper-hemisphere views
	std::uint32_t sheetResolution = 512u; // 256 / 512 / 1024 (power of two >= 256)
	std::uint32_t maxSlices = 512u;       // Texture2DArray upper bound (D3D11 max 2048)
	std::uint32_t maxBakesPerFrame = 1u;  // Render-thread bake cap (~0.5-1.5 ms/frame)
	std::uint32_t maxUploadsPerFrame = 8u; // Fast DDC cache-hit upload cap per frame
	float minTreeSpan = 200.0f;           // Skip tiny <200u harvestable flora/shrubs
	std::filesystem::path ddcRoot = "Data\\SKSE\\Plugins\\StreamLOD\\DDC";
};

struct ImpostorBakerStats
{
	std::uint32_t totalModelsQueued = 0u;
	std::uint32_t residentSlices = 0u;
	std::uint32_t cacheHits = 0u;
	std::uint32_t bakedOnGpu = 0u;
	std::uint32_t skippedSmallOrEmpty = 0u;
	std::uint32_t pendingPrepare = 0u;
	std::uint32_t pendingGpuBake = 0u;
	std::uint32_t pendingCompress = 0u;
	std::uint32_t pendingUpload = 0u;
	std::uint32_t arraySliceCapacity = 0u;
	std::uint32_t sheetResolution = 0u;
	std::uint32_t gridDim = 0u;
};

// D3D11 offscreen octahedral impostor baker + BC3/BC4 Texture2DArray atlas manager
// with crash-safe content-addressed DDC disk persistence and background CPU workers.
class GpuImpostorBaker
{
public:
	~GpuImpostorBaker();

	void SetupResources(const ImpostorBakeConfig& config = {});
	void ClearShaderCache();
	void Release();
	void PauseForCacheClear();

	// Begins streaming/baking impostors for all unique tree NIFs referenced by the active worldspace.
	// Deduplicates slices by canonical NIF path so multiple TREE FormIDs sharing one NIF share one slice.
	bool BeginWorldspaceModels(
		ID3D11Device* device,
		std::shared_ptr<const VirtualFileSystem> vfs,
		std::shared_ptr<const TruePbrCatalog> pbrCatalog,
		const std::vector<IndexedBaseModel>& allModels,
		const std::vector<std::uint32_t>& activeModelIndices,
		const ImpostorBakeConfig& config);

	// Advances budgeted GPU bakes & DDC uploads on the render thread.
	// Returns true when at least one new slice became resident this frame.
	bool Tick(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		float currentTimer,
		std::uint32_t maxBakesThisFrame,
		std::uint32_t maxUploadsThisFrame);

	[[nodiscard]] bool IsReady() const noexcept { return initialized_ && arrayCapacity_ > 0u; }
	[[nodiscard]] std::uint32_t GetResidentSliceCount() const noexcept
	{
		return residentSlices_.load(std::memory_order_relaxed);
	}
	[[nodiscard]] ID3D11ShaderResourceView* GetAlbedoArraySRV() const noexcept { return albedoArraySRV_.get(); }
	[[nodiscard]] ID3D11ShaderResourceView* GetNormalRoughArraySRV() const noexcept { return normalRoughArraySRV_.get(); }
	[[nodiscard]] ID3D11ShaderResourceView* GetDepthArraySRV() const noexcept { return depthArraySRV_.get(); }
	[[nodiscard]] ID3D11ShaderResourceView* GetModelMetaSRV() const noexcept
	{
		return modelMetaBuf_ ? modelMetaBuf_->srv.get() : nullptr;
	}
	[[nodiscard]] ImpostorBakerStats GetStats() const;

private:
	struct alignas(16) BakeParamsCB
	{
		float sphereCenterAndRadius[4]{};
		float viewRight[4]{};
		float viewUp[4]{};
		float viewForward[4]{};
		float colorScaleAndCutoff[4]{};
		float roughnessAndFlags[4]{};
	};
	STATIC_ASSERT_ALIGNAS_16(BakeParamsCB);

	struct PrepareJob
	{
		std::uint32_t sliceIndex = 0u;
		std::string modelPath;
		std::vector<std::uint32_t> targetModelIndices;
	};

	struct SubmeshTextureBytes
	{
		std::vector<std::uint8_t> diffuseDds;
		std::vector<std::uint8_t> rmaosDds;
	};

	struct GpuBakeJob
	{
		std::uint32_t sliceIndex = 0u;
		ContentHash cacheKey{};
		std::vector<std::uint32_t> targetModelIndices;
		NifModel model;
		BoundingSphere framingSphere{};
		std::vector<SubmeshTextureBytes> submeshTextures;
		bool isTruePbr = false;
	};

	struct CompressJob
	{
		std::uint32_t sliceIndex = 0u;
		ContentHash cacheKey{};
		std::vector<std::uint32_t> targetModelIndices;
		BoundingSphere framingSphere{};
		bool isTruePbr = false;
		Rgba8Image albedoMip0;
		Rgba8Image normalRoughMip0;
		R8Image depthMip0;
	};

	struct ReadyUploadJob
	{
		std::uint32_t sliceIndex = 0u;
		std::vector<std::uint32_t> targetModelIndices;
		ImpostorAssetBlob blob;
		bool fromCache = false;
	};

	void StopWorker();
	void WorkerLoop(std::stop_token st);
	void ProcessPrepareJob(PrepareJob&& job);
	void ProcessCompressJob(CompressJob&& job);

	bool AllocateTextureArrays(ID3D11Device* device, std::uint32_t sliceCount);
	bool AllocateOffscreenBakeTargets(ID3D11Device* device);
	bool CreateStaticBakeStates(ID3D11Device* device);
	bool EnsureModelMetaBuffer(ID3D11Device* device, std::uint32_t modelCount);
	void UploadModelMetaBuffer(ID3D11DeviceContext* ctx);

	bool ExecuteSingleGpuBake(ID3D11Device* device, ID3D11DeviceContext* ctx, const GpuBakeJob& job, CompressJob& outReadback);
	bool UploadCompressedSlice(ID3D11DeviceContext* ctx, const ReadyUploadJob& job, float currentTimer);

	ID3D11VertexShader* GetBakeVS();
	ID3D11PixelShader* GetBakePS();

	ImpostorBakeConfig config_{};
	std::unique_ptr<DiskCache> diskCache_;
	std::shared_ptr<const VirtualFileSystem> vfs_;
	std::shared_ptr<const TruePbrCatalog> pbrCatalog_;

	std::uint32_t arrayCapacity_ = 0u;
	std::uint32_t mipLevels_ = 1u;
	std::uint32_t bakeResolution_ = 1024u;
	bool initialized_ = false;
	bool metaDirty_ = false;
	std::atomic<bool> warnedCompressFail_{ false };
	std::atomic<bool> warnedDdcWriteFail_{ false };

	// Texture2DArray outputs (BC3 albedo+alpha, BC3 normal+roughness, BC4 depth)
	winrt::com_ptr<ID3D11Texture2D> albedoArrayTex_;
	winrt::com_ptr<ID3D11ShaderResourceView> albedoArraySRV_;
	winrt::com_ptr<ID3D11Texture2D> normalRoughArrayTex_;
	winrt::com_ptr<ID3D11ShaderResourceView> normalRoughArraySRV_;
	winrt::com_ptr<ID3D11Texture2D> depthArrayTex_;
	winrt::com_ptr<ID3D11ShaderResourceView> depthArraySRV_;

	// Reusable offscreen bake targets + staging readback buffers (1x sheetResolution^2)
	winrt::com_ptr<ID3D11Texture2D> bakeAlbedoRT_;
	winrt::com_ptr<ID3D11RenderTargetView> bakeAlbedoRTV_;
	winrt::com_ptr<ID3D11Texture2D> bakeNormalRT_;
	winrt::com_ptr<ID3D11RenderTargetView> bakeNormalRTV_;
	winrt::com_ptr<ID3D11Texture2D> bakeDepthRT_;
	winrt::com_ptr<ID3D11RenderTargetView> bakeDepthRTV_;
	winrt::com_ptr<ID3D11Texture2D> bakeDSVTex_;
	winrt::com_ptr<ID3D11DepthStencilView> bakeDSV_;

	winrt::com_ptr<ID3D11Texture2D> stagingAlbedo_;
	winrt::com_ptr<ID3D11Texture2D> stagingNormal_;
	winrt::com_ptr<ID3D11Texture2D> stagingDepth_;

	// Reusable D3D11 states & shaders for offscreen baking
	std::unique_ptr<ConstantBuffer> bakeParamsCB_;
	winrt::com_ptr<ID3D11DepthStencilState> bakeDSState_;
	winrt::com_ptr<ID3D11RasterizerState> bakeRSCullBack_;
	winrt::com_ptr<ID3D11RasterizerState> bakeRSCullNone_;
	winrt::com_ptr<ID3D11BlendState> bakeBlendOpaque_;
	winrt::com_ptr<ID3D11SamplerState> bakeLinearWrapSampler_;
	winrt::com_ptr<ID3D11ShaderResourceView> fallbackWhiteSRV_;

	ID3D11VertexShader* bakeVS_ = nullptr;
	ID3D11PixelShader* bakePS_ = nullptr;

	// Per-model GPU metadata table (indexed by WorldIndex::models index)
	std::vector<GpuImpostorModelMeta> modelMetaCPU_;
	std::unique_ptr<Buffer> modelMetaBuf_;

	// Async worker thread & thread-safe queues
	mutable std::mutex queueMutex_;
	std::condition_variable_any queueCv_;
	std::deque<PrepareJob> prepareQueue_;
	std::deque<GpuBakeJob> gpuBakeQueue_;
	std::deque<CompressJob> compressQueue_;
	std::deque<ReadyUploadJob> uploadQueue_;
	std::jthread worker_;
	std::uint64_t generation_ = 0u;

	std::atomic<std::uint32_t> totalModelsQueued_{ 0u };
	std::atomic<std::uint32_t> residentSlices_{ 0u };
	std::atomic<std::uint32_t> cacheHits_{ 0u };
	std::atomic<std::uint32_t> bakedOnGpu_{ 0u };
	std::atomic<std::uint32_t> skippedSmall_{ 0u };
};

} // namespace streamlod::adapter
