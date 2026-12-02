#pragma once

#include <d3d11.h>
#include <winrt/base.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "StreamLOD/GpuCullPipeline.h"
#include "StreamLOD/GpuImpostorBaker.h"
#include "StreamLOD/HostBridge.h"
#include "streamlod/BsaArchive.h"
#include "streamlod/PbrCatalog.h"
#include "streamlod/PluginScanner.h"
#include "streamlod/TestSceneGenerator.h"
#include "streamlod/Types.h"
#include "streamlod/WorldIndex.h"

/**
 * @brief Runtime GPU-driven streaming LOD engine (Community Shaders / Bottled Shaders / Open Shaders feature).
 *
 * Milestone 0: 10k instanced test meshes PoC (toggleable in UI for A/B diagnostics).
 * Milestone 1a: Full runtime GPU-instanced tree LOD via 360-degree hemi-octahedral impostors:
 *   - Built-in async TES4 plugin scanner + persistent binary WorldIndex (`StreamLOD/world_index.bin`)
 *   - Layered BSA v104/v105 + loose VFS + SSE/LE NIF loader + TruePBR/PBRNifPatcher catalog
 *   - Budgeted GPU offscreen impostor baker + FoliageAlpha coverage-preserving mips + BC3/BC4 DDC cache
 *   - 1 DrawIndexedInstancedIndirect batch for all distant forests, live EnableParent visibility bitset,
 *     live 5x5 cell handoff, Hi-Z culling, motion vectors, Linear Lighting, Weather Fog, Water Reflections,
 *     and live toggleable native `.btt` tree LOD suppression.
 */
struct StreamLOD : Feature
{
public:
	virtual inline std::string GetName() override { return "Stream LOD"; }
	virtual std::string GetDisplayName() override { return T("feature.stream_lod.name", "Stream LOD"); }
	virtual inline std::string GetShortName() override { return "StreamLOD"; }
	virtual inline std::string_view GetShaderDefineName() override { return "STREAM_LOD"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }

	virtual bool HasShaderDefine(RE::BSShader::Type) override { return false; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.stream_lod.description",
				"Runtime GPU-driven streaming LOD engine replacing static offline LOD with on-demand instancing, 360-degree octahedral impostors, and virtual texturing."),
			{
				T("feature.stream_lod.key_feature_1", "Zero offline generation: scans active load order in <1s with persistent binary WorldIndex + DDC cache"),
				T("feature.stream_lod.key_feature_2", "Draws all distant forests in 1 DrawIndexedInstancedIndirect call via 360-degree octahedral impostors"),
				T("feature.stream_lod.key_feature_3", "GPU compute culling with frustum, live 5x5 active-cell bitmask, EnableParent states, and Hi-Z occlusion"),
				T("feature.stream_lod.key_feature_4", "Matches host Linear Lighting, Effects11, TruePBR, weather fog, Terrain Shadows, Skylighting, and Water Reflections")
			}
		};
	}

	enum class ImpostorQuality : uint32_t
	{
		Performance = 0, // 256x256 sheet, 6x6 grid (~0.21 MB/tree)
		Balanced = 1,    // 512x512 sheet, 8x8 grid (~0.85 MB/tree) [Default]
		High = 2         // 1024x1024 sheet, 12x12 grid (~3.33 MB/tree)
	};

	struct Settings
	{
		bool Enabled = true;

		// Milestone 1a — Octahedral Tree Impostor LOD (default active mode)
		bool EnableTreeImpostors = true;
		bool SuppressVanillaTreeLOD = true;
		uint32_t ImpostorQualityPreset = static_cast<uint32_t>(ImpostorQuality::Balanced);
		uint32_t MaxImpostorSlices = 512u;
		uint32_t MaxBakesPerFrame = 1u;
		bool PrewarmCurrentWorldspace = false;
		float MinTreeSpan = 200.0f;
		float ImpostorAlphaCutoff = 0.45f;
		float ImpostorParallaxStrength = 0.65f;
		float ImpostorFadeInSeconds = 0.35f;

		// Milestone 0 — Rendering Proof-of-Concept mode (diagnostic test scene)
		bool EnableTestScene = false;
		uint32_t TestInstanceCount = 10000u;
		bool AnchorTestSceneToWhiterun = true;
		bool IncludeCellBeacons = true;
		bool DebugColorByCell = false;

		// GPU culling controls
		bool EnableFrustumCulling = true;
		bool EnableActiveCellCulling = true;
		bool EnableHiZCulling = true;
		float MaxRenderDistance = 160000.0f;
		float MinPixelSize = 1.5f;
		float OcclusionBias = 0.001f;

		// Render pass integration
		bool EnableReflectionsPass = true;

		// Independent native LOD suppression toggles (M2 / M3)
		bool SuppressVanillaTerrainLOD = false;
		bool SuppressVanillaObjectLOD = false;
	};

	Settings settings{};

	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	virtual void SetupResources() override;
	virtual void Reset() override;
	virtual void ClearShaderCache() override;
	virtual void PostPostLoad() override;
	virtual void DataLoaded() override;
	virtual void ReflectionsPrepass() override;

	/** @brief Executes StreamLOD GPU cull + indirect deferred draw inside Deferred::Main_RenderWorld_BlendedDecals. */
	void RenderDeferred();

	/** @brief Renders StreamLOD into water reflection cubemaps using the forward pixel shader permutation. */
	void RenderReflections(RE::NiCamera* reflectionCamera);

	/** @brief Hook for suppressing vanilla `.btt` distant tree draw calls when M1a is active. */
	struct Hooks
	{
		template <int N>
		struct BSBatchRenderer__RenderPassImmediately
		{
			static void thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		using RenderPass1 = BSBatchRenderer__RenderPassImmediately<1>;
		using RenderPass2 = BSBatchRenderer__RenderPassImmediately<2>;

		static void Install();
	};

private:
	// Constant buffer shared byte-for-byte with `StreamLODTest.hlsl` & `TreeImpostor.hlsl` (`cbuffer RenderParams : register(b0)`).
	struct alignas(16) RenderParamsCB
	{
		float fogNearColor[4]{};   // rgb = near fog color, w = fogValid (0/1)
		float fogFarColor[4]{};    // rgb = far fog color, w = debugColorByCell (0/1)
		float fogParam[4]{};       // x = near/(far-near), y = 1/(far-near), z = fogPower, w = fogMax
		int32_t activeGridOriginX = 0;
		int32_t activeGridOriginY = 0;
		uint32_t activeGridLength = 0u;
		uint32_t flags = 0u;       // bit 0 = reverseZ, bit 1 = inReflection
		float impostorTuning[4]{}; // x = alphaCutoff, y = parallaxStrength, z = fadeInSeconds, w = sheetResolution
	};
	STATIC_ASSERT_ALIGNAS_16(RenderParamsCB);

	struct WorldDataBundle
	{
		streamlod::WorldIndex index;
		std::shared_ptr<const streamlod::VirtualFileSystem> vfs;
		std::shared_ptr<const streamlod::TruePbrCatalog> pbrCatalog;
		double loadMilliseconds = 0.0;
		bool loadedFromCache = false;
		uint32_t pluginsScanned = 0u;
		uint32_t bsasMounted = 0u;
		uint32_t pbrRulesLoaded = 0u;
	};

	struct EnableParentLink
	{
		uint32_t instanceIndex = 0u;
		streamlod::FormId refFormId = streamlod::kInvalidFormId;
		streamlod::FormId enableParentFormId = streamlod::kInvalidFormId;
		bool opposite = false;
		bool initiallyDisabled = false;
	};

	void StartAsyncWorldDiscovery(bool forceRescan = false);
	void PollWorldDataAndActivateWorldspace(ID3D11Device* device, ID3D11DeviceContext* ctx);
	void ActivateWorldspace(ID3D11Device* device, ID3D11DeviceContext* ctx, streamlod::WorldspaceId worldspaceId);
	void UpdateEnableParentBitset(ID3D11DeviceContext* ctx, bool forceUpdate);

	bool CreateQuadAndTestMeshResources(ID3D11Device* device);
	bool CreatePipelineStates(ID3D11Device* device);
	bool EnsureTestSceneUploaded(ID3D11Device* device);
	void RebuildTestSceneAround(const streamlod::Vec3& anchor);
	streamlod::adapter::ImpostorBakeConfig BuildBakerConfig() const;

	void RenderTreeImpostorsPass(ID3D11Device* device, ID3D11DeviceContext* ctx, RE::NiCamera* cam, bool deferredPass, bool reverseZ);
	void RenderTestScenePass(ID3D11Device* device, ID3D11DeviceContext* ctx, RE::NiCamera* cam, bool deferredPass, bool reverseZ);

	ID3D11VertexShader* GetTestVS();
	ID3D11PixelShader* GetTestPS(bool deferredPass, bool reverseZ);
	ID3D11VertexShader* GetTreeImpostorVS();
	ID3D11PixelShader* GetTreeImpostorPS(bool deferredPass, bool reverseZ);
	void ClearPixelShaderCache();

	// GPU pipelines
	streamlod::adapter::GpuCullPipeline treeCullPipeline_{};
	streamlod::adapter::GpuCullPipeline testCullPipeline_{};
	streamlod::adapter::GpuImpostorBaker impostorBaker_{};
	HiZPyramid localHiZ_{};

	// Shared D3D11 resources
	std::unique_ptr<ConstantBuffer> renderParamsCB_;
	winrt::com_ptr<ID3D11Buffer> quadIndexBuf_;

	// Milestone 0 test mesh resources
	std::unique_ptr<Buffer> testMeshVerticesBuf_;
	winrt::com_ptr<ID3D11Buffer> testMeshIndexBuf_;
	uint32_t testMeshIndexCount_ = 0u;

	// Milestone 1a live EnableParent visibility bitset (1 bit per tree instance in active worldspace)
	std::vector<EnableParentLink> enableParentLinks_;
	std::vector<uint32_t> visibilityBitsCPU_;
	std::unique_ptr<Buffer> visibilityBitsBuf_;
	uint32_t lastEnableParentPollFrame_ = UINT32_MAX;

	// D3D11 pipeline states
	winrt::com_ptr<ID3D11DepthStencilState> dsStateStandardZ_;
	winrt::com_ptr<ID3D11DepthStencilState> dsStateReverseZ_;
	winrt::com_ptr<ID3D11RasterizerState> rsStateSolid_;
	winrt::com_ptr<ID3D11RasterizerState> rsStateDoubleSided_;
	winrt::com_ptr<ID3D11BlendState> blendStateOpaque_;
	winrt::com_ptr<ID3D11SamplerState> linearSampler_;

	// Compiled shaders
	ID3D11VertexShader* testVS_ = nullptr;
	ID3D11PixelShader* testPSDeferred_ = nullptr;
	ID3D11PixelShader* testPSForward_ = nullptr;
	ID3D11VertexShader* treeVS_ = nullptr;
	ID3D11PixelShader* treePSDeferred_ = nullptr;
	ID3D11PixelShader* treePSForward_ = nullptr;
	bool cachedPSReverseZ_ = false;

	// Background world-index discovery state
	std::mutex worldDataMutex_;
	std::shared_ptr<WorldDataBundle> worldData_;
	std::jthread scanThread_;
	std::atomic<bool> scanInProgress_{ false };
	std::string scanStatus_{ "Waiting for DataLoaded" };

	// Active worldspace runtime state
	streamlod::WorldspaceId activeWorldspaceId_ = streamlod::kInvalidFormId;
	std::string activeWorldspaceName_;
	bool bakerConfigDirty_ = false;

	bool resourcesReady_ = false;
	bool testSceneDirty_ = true;
	bool useCustomAnchor_ = false;
	streamlod::Vec3 customAnchor_{};

	// Live diagnostics
	streamlod::ActiveCellGrid lastActiveGrid_{};
	bool lastHiZValid_ = false;
	bool lastReverseZ_ = false;
	uint32_t lastFrameRendered_ = UINT32_MAX;
};
