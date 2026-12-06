#pragma once

#include <d3d11.h>
#include <winrt/base.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "StreamLOD/GpuCullPipeline.h"
#include "StreamLOD/GpuDistantGrassManager.h"
#include "StreamLOD/GpuDistantLightManager.h"
#include "StreamLOD/GpuDistantVfxManager.h"
#include "StreamLOD/GpuImpostorBaker.h"
#include "StreamLOD/GpuStaticObjectManager.h"
#include "StreamLOD/GpuTerrainManager.h"
#include "StreamLOD/GpuTree3DManager.h"
#include "StreamLOD/HostBridge.h"
#include "streamlod/AdaptiveLodController.h"
#include "streamlod/BosSwapCatalog.h"
#include "streamlod/BsaArchive.h"
#include "streamlod/DiskCache.h"
#include "streamlod/GrassCacheReader.h"
#include "streamlod/GrassTypes.h"
#include "streamlod/PbrCatalog.h"
#include "streamlod/PluginScanner.h"
#include "streamlod/QualityPreset.h"
#include "streamlod/RuleCatalog.h"
#include "streamlod/SeasonSwapCatalog.h"
#include "streamlod/TestSceneGenerator.h"
#include "streamlod/Types.h"
#include "streamlod/WorldIndex.h"

/**
 * @brief Runtime GPU-driven streaming LOD engine for Community Shaders / Bottled Shaders / Open Shaders.
 *
 * Replaces static offline tree, terrain, and object LOD with runtime GPU-driven streaming:
 *   - Built-in async plugin scanner + persistent binary WorldIndex (`StreamLOD/world_index.bin`)
 *   - Layered BSA + loose VFS + NIF loader + TruePBR, Base Object Swapper, Seasons of Skyrim & JSON rules
 *   - GPU terrain clipmap (CDLOD) + 3-tier Runtime Virtual Texturing + live Terrain Shadows heightmap feed
 *   - Near-ring 3D tree meshes cross-fading into 360-degree octahedral tree impostors
 *   - 3-tier GPU-instanced static object LOD, distant night lights, and distant animated VFX
 *   - Automatic VRAM-aware quality presets and runtime disk cache management
 */
struct StreamLOD : Feature
{
public:
	virtual inline std::string GetName() override { return "Dynamic LOD"; }
	virtual std::string GetDisplayName() override { return T("feature.stream_lod.name", "Dynamic LOD"); }
	virtual inline std::string GetShortName() override { return "StreamLOD"; }
	virtual inline std::string_view GetShaderDefineName() override { return "STREAM_LOD"; }
	virtual std::string_view GetCategory() const override { return streamlod::host::GetStreamLodFeatureCategory(); }

	virtual bool HasShaderDefine(RE::BSShader::Type) override { return false; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.stream_lod.description",
				"Runtime GPU-driven streaming LOD engine replacing offline tree, terrain, and object LOD with live on-demand instancing, octahedral impostors, and virtual texturing."),
			{
				T("feature.stream_lod.key_feature_1", "Zero offline LOD generation: automatically adapts to your active load order with persistent disk caching"),
				T("feature.stream_lod.key_feature_2", "Seamless distant terrain, 3D + octahedral trees, static architecture/mountains, distant night lights, and waterfalls"),
				T("feature.stream_lod.key_feature_3", "Automatic VRAM-aware quality presets with GPU frustum, active-cell handoff, and Hi-Z occlusion culling"),
				T("feature.stream_lod.key_feature_4", "Full lighting, weather fog, snow cover, wetness, Terrain Shadows, Seasons of Skyrim, and water reflection integration")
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
		uint32_t QualityPreset = static_cast<uint32_t>(streamlod::QualityPreset::Auto);

		// Trees — Octahedral Impostors & Near-Ring 3D Meshes
		bool EnableTreeImpostors = true;
		bool SuppressVanillaTreeLOD = true;
		bool EnableBosSwaps = true;
		bool EnableDepthPrepass = true;
		uint32_t DepthPrepassMode = 2u; // 0 = Off, 1 = Terrain & Trees, 2 = Terrain + Trees + Large Occluders, 3 = Full (All Statics)
		uint32_t ImpostorQualityPreset = static_cast<uint32_t>(ImpostorQuality::Balanced);
		uint32_t MaxImpostorSlices = 512u; // 0 = Unlimited (up to 2048)
		uint32_t MaxBakesPerFrame = 2u;
		bool PrewarmCurrentWorldspace = false;
		float MinTreeSpan = 200.0f;
		float ImpostorAlphaCutoff = 0.35f;
		float ImpostorParallaxStrength = 0.65f;
		float ImpostorFadeInSeconds = 0.35f;
		float ActiveCellFadeSeconds = 0.35f; // Smooth screen-door fade-out across 5x5 cell handoff (0 = instant)

		// Milestone 1b — Tier-0 Near-Ring 3D Tree Mesh LOD (5-12 cells)
		bool EnableTree3DMeshes = true;
		float Tree3DMaxDistance = 28000.0f; // 0 = Unlimited (full MaxRenderDistance)
		float Tree3DFadeWidth = 4096.0f;
		float Tree3DTriangleRatio = 0.35f;
		uint32_t MaxTree3DModels = 96u; // 0 = Unlimited (all unique models in active worldspace)
		bool RenderTree3DInReflections = false;

		// Milestone 2 — GPU Terrain Geometry Clipmap (CDLOD) + RVT + Global Macro Atlas
		bool EnableTerrainLOD = true;
		bool SuppressVanillaTerrainLOD = true;
		bool EnableTerrainRvt = true;
		bool EnableNearTerrainRvt = true;
		bool EnableDistantWater = false; // Keep false while native BSWaterShader distant water is active
		uint32_t TerrainClipmapGridSize = 256u; // 128 (Compact), 256 (Balanced), 512 (High)
		uint32_t TerrainMacroAtlasMode = 0u;    // 0 = Auto (4096 large / 2048 small), 1 = 2048, 2 = 4096, 3 = Off
		uint32_t TerrainRvtBakesPerFrame = 6u;
		uint32_t TerrainRvtPageCount = 256u;
		uint32_t TerrainNearRvtResolution = 256u; // 256 (Balanced) or 512 (High, 8u/texel)
		uint32_t TerrainNearRvtPageCount = 96u;
		float TerrainMicroDetailStrength = 0.55f;

		// Milestone 3/4 — GPU-Instanced Static Object LOD (Mountains, Rocks, Architecture)
		bool EnableStaticObjectLOD = true;
		bool SuppressVanillaObjectLOD = true;
		uint32_t MaxStaticModels = 1024u;          // 0 = Unlimited (up to 4096 unique static variants in LRU pool)
		float StaticTriangleRatio = 0.85f;         // Balanced Near LOD0 triangle budget default
		float StaticFarLodDistance = 22000.0f;     // Distance beyond which static meshes use Mid LOD1 (0 = Off)
		float StaticFarLodRatio = 0.30f;           // Triangle budget for Mid LOD1 index buffer (0.10..1.0)
		float StaticUltraFarLodDistance = 65000.0f;// Distance beyond which static meshes use Ultra-Far LOD2 (0 = Off)
		float StaticUltraFarLodRatio = 0.12f;      // Triangle budget for Ultra-Far LOD2 index buffer (0.05..0.60)
		float StaticOccluderMinRadius = 384.0f;    // Min world boundRadius (units) for Occluder-Only StaticDepth (Mode 2)
		float StaticMaxDistance = 0.0f;            // 0 = Unlimited (full MaxRenderDistance)
		float StaticMinPixelSize = 3.5f;
		bool PreferAuthoredStaticLod = false;
		bool RenderStaticsInReflections = false;

		// Milestone 5 — Runtime Dynamic LOD (Animated Statics, Doors, Distant Lights, Distant VFX & Rules)
		bool EnableRulesEngine = true;
		bool EnableDistantLights = true;
		float DistantLightsMaxDistance = 180000.0f;
		float DistantLightsIntensity = 1.0f;
		float DistantLightsSize = 1.0f;
		bool EnableDistantVfx = true;
		float DistantVfxMaxDistance = 160000.0f;
		float DistantVfxAlpha = 1.0f;

		// Milestone 6 — Cities, Partial-LAND Borderlands, TerrainShadows, Seasons & 3D World Map
		bool EnableChildWorldspaceParentLOD = true;       // Composite parent worldspace LOD inside walled cities (Solitude/Whiterun/etc.)
		bool EnableCoverageAwareVanillaSuppression = true;// Preserve borderland .btr/.bto/.btt outside StreamLOD LAND (Beyond Skyrim: Bruma)
		bool EnableLiveTerrainShadowsFeed = true;         // Feed M2 16-bit heightmap directly into TerrainShadows (zero .dds files!)
		bool PreferLiveTerrainShadowsOverDisk = false;    // Override existing disk heightmaps with StreamLOD live heightmap
		bool EnableSeasonsOfSkyrim = true;                // Apply runtime po3_SeasonsOfSkyrim tree/static/terrain swaps
		uint32_t SeasonOverride = 0u;                     // 0=Auto (Calendar), 1=Spring, 2=Summer, 3=Autumn, 4=Winter
		bool EnableWorldMapLOD = false;                   // Opt-in: render M2 CDLOD + 4K Macro Atlas in 3D World Map (preserves authored map mods by default)

		// Experimental — Distant Grass LOD (off by default)
		bool EnableDistantGrassLOD = false;
		bool PreferGrassCacheCgid = true;                 // Auto-stream Data/Grass/*.cgid cells when installed, procedural fallback otherwise
		float DistantGrassMaxDistance = 28000.0f;
		float DistantGrassMinDistanceOverride = 0.0f;     // 0 = Auto-align with GrassOptimizations / INI fGrassStartFadeDistance
		float DistantGrassDensity = 1.0f;
		float DistantGrassHeightScale = 1.0f;
		float DistantGrassWindStrength = 1.0f;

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
		float MaxRenderDistance = 320000.0f;
		float MinPixelSize = 1.5f;
		float OcclusionBias = 0.001f;

		// Render pass integration
		bool EnableReflectionsPass = true;

		// Adaptive LOD (opt-in zero-stutter per-frame quality governor)
		bool EnableAdaptiveLOD = false;
		uint32_t AdaptiveLodMode = 0u;      // 0 = Target FPS (with CPU-bound guard), 1 = Target GPU Budget (ms)
		float AdaptiveTargetFps = 60.0f;    // Target total FPS in mode 0
		float AdaptiveTargetGpuMs = 3.0f;   // Target Dynamic LOD GPU budget (ms) in mode 1
		bool AdaptiveLodAggressive = false; // Allow trimming max horizon distances below 40% floor

		// Disk cache management
		uint32_t CacheMaxSizeGB = 8u;       // Automatic LRU DDC disk limit in GB (0 = Unlimited)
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

	/** @brief Executes StreamLOD depth prepass inside Main_RenderDepth so volumetric mist/godrays/SSGI occlude against LOD trees. */
	void RenderDepthPrepass(bool a1 = false, bool a2 = false);

	/** @brief Executes StreamLOD GPU cull + indirect deferred draw inside Deferred::Main_RenderWorld_BlendedDecals. */
	void RenderDeferred();

	/** @brief Renders post-deferred Milestone 5 distant VFX (waterfalls/fire/smoke) & distant point-light glow sprites into kMAIN HDR after water/transparents. */
	void RenderPostDeferred();

	/** @brief Renders StreamLOD into water reflection cubemaps using the forward pixel shader permutation. */
	void RenderReflections(RE::NiCamera* reflectionCamera);

	/** @brief Effective depth prepass mode (0 = Off, 1 = Terrain & Trees, 2 = + Large Occluders, 3 = Full All Statics). */
	[[nodiscard]] uint32_t GetEffectiveDepthPrepassMode() const noexcept
	{
		return settings.EnableDepthPrepass ? std::min(settings.DepthPrepassMode, 3u) : 0u;
	}

	/** @brief Returns true when StreamLOD GPU Terrain LOD is actively replacing vanilla .btr terrain
	 *         (used by FeatureBuffer / Lighting.hlsl to suppress active-cell vanilla .btr LOD_LAND_BLEND). */
	[[nodiscard]] bool IsSuppressingActiveTerrainLodBlend() const noexcept
	{
		return loaded && settings.Enabled && settings.EnableTerrainLOD &&
		       settings.SuppressVanillaTerrainLOD && terrainManager_.IsAtlasReady();
	}

	/** @brief Primary-view draw calls submitted by StreamLOD during the latest rendered frame (for Performance Overlay). */
	[[nodiscard]] uint32_t GetLastFrameDrawCalls() const noexcept { return lastFrameDrawCalls_; }

	/** @brief Returns true iff a StreamLOD::* profiler pass is actively scheduled under current settings. */
	[[nodiscard]] bool IsProfilerPassActive(std::string_view passName) const noexcept;

	/** @brief Summed GPU time (ms) of all active StreamLOD::* profiler passes (for Performance Overlay). */
	[[nodiscard]] float GetLastFrameGpuTimeMs() const;

	/** @brief Hooks for suppressing vanilla `.btt` distant trees and running StreamLOD's depth prepass. */
	struct Hooks
	{
		struct Main_RenderDepth
		{
			static void thunk(bool a1, bool a2);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <int N>
		struct BSBatchRenderer__RenderPassImmediately
		{
			static void thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		using RenderPassDirect = BSBatchRenderer__RenderPassImmediately<0>;
		using RenderPass1 = BSBatchRenderer__RenderPassImmediately<1>;
		using RenderPass2 = BSBatchRenderer__RenderPassImmediately<2>;
		using RenderPass3 = BSBatchRenderer__RenderPassImmediately<3>;
		using RenderPass4 = BSBatchRenderer__RenderPassImmediately<4>;

		static void Install();
	};

private:
	enum class TreePassKind : uint8_t
	{
		DepthPrepass = 0,
		DeferredColor = 1,
		Reflections = 2
	};

	// Constant buffer shared byte-for-byte with `StreamLODTest.hlsl`, `TreeImpostor.hlsl`, & `Tree3D.hlsl` (`cbuffer RenderParams : register(b0)`).
	struct alignas(16) RenderParamsCB
	{
		float fogNearColor[4]{};    // rgb = near fog color, w = fogValid (0/1)
		float fogFarColor[4]{};     // rgb = far fog color, w = debugColorByCell (0/1)
		float fogParam[4]{};        // x = near/(far-near), y = 1/(far-near), z = fogPower, w = fogMax
		int32_t activeGridOriginX = 0;
		int32_t activeGridOriginY = 0;
		uint32_t activeGridLength = 0u;
		uint32_t flags = 0u;        // bit 0 = reverseZ, bit 1 = inReflection, bit 2 = eyeRight (VR stereo)
		float impostorTuning[4]{};  // x = alphaCutoff, y = parallaxStrength, z = fadeInSeconds, w = sheetResolution
		float crossFadeParams[4]{}; // x = fadeStart, y = invFadeWidth (0=off), z = fadeEnd, w = unused
		float currentTimer = 0.0f;
		uint32_t ditherFrameCount = 0u;
		float timingReserved[2]{};
	};
	STATIC_ASSERT_ALIGNAS_16(RenderParamsCB);

	// Per-active-cell smooth fade-out factors packed as float4[16] (`cbuffer CellFadeParams : register(b2)`).
	struct alignas(16) CellFadeCB
	{
		float cellFade[64]{};
	};
	STATIC_ASSERT_ALIGNAS_16(CellFadeCB);

	struct WorldDataBundle
	{
		streamlod::WorldIndex index;
		std::shared_ptr<const streamlod::VirtualFileSystem> vfs;
		std::shared_ptr<const streamlod::TruePbrCatalog> pbrCatalog;
		std::shared_ptr<const streamlod::BosSwapCatalog> bosCatalog;
		std::shared_ptr<const streamlod::RuleCatalog> ruleCatalog;
		std::shared_ptr<const streamlod::SeasonSwapCatalog> seasonCatalog;
		double loadMilliseconds = 0.0;
		bool loadedFromCache = false;
		uint32_t pluginsScanned = 0u;
		uint32_t bsasMounted = 0u;
		uint32_t pbrRulesLoaded = 0u;
		uint32_t bosFilesParsed = 0u;
		uint32_t bosRulesLoaded = 0u;
		uint32_t customRuleFiles = 0u;
		uint32_t customRulesLoaded = 0u;
		uint32_t seasonRuleFiles = 0u;
		uint32_t seasonRulesLoaded = 0u;
		streamlod::SeasonCatalogStats seasonStats{};
		bool seasonConfigFound = false;
		int seasonConfigType = 5;
		bool seasonHasSnowPlugin = false;
	};

	struct EnableParentLink
	{
		uint32_t instanceIndex = 0u;
		streamlod::FormId refFormId = streamlod::kInvalidFormId;
		streamlod::FormId enableParentFormId = streamlod::kInvalidFormId;
		bool opposite = false;
		bool initiallyDisabled = false;
	};

	static constexpr uint32_t kVisReadbackSlots = 3u;
	static constexpr uint32_t kMaxReadbackBuckets = 2048u;

	struct VisReadbackSlot
	{
		winrt::com_ptr<ID3D11Buffer> staging;
		uint32_t submitFrame = UINT32_MAX;
		uint32_t bucketCount = 0u;
		bool hasImpostors = false;
		bool fromPrepass = false;
		bool pending = false;
	};

	enum class AutotestPhase : uint8_t
	{
		Idle = 0,
		WaitMainMenuAndLoadSave,
		WaitWorldReady,
		WaitResident,
		StartStep,
		WaitStepSaveLoad,
		WaitSettle,
		Completed
	};

	struct AutotestStepConfig
	{
		std::string name;
		std::string loadSave;
		std::vector<std::string> consoleCommands;
		std::string waitWorldspace;
		json settingsPatch = json::object();
		uint32_t settleFrames = 45u;
		bool screenshot = true;
	};

	struct AutotestState
	{
		AutotestPhase phase = AutotestPhase::Idle;
		uint32_t pollCounter = 0u;
		bool dataLoaded = false;
		std::chrono::steady_clock::time_point dataLoadedTime{};

		std::filesystem::path configPath;
		std::filesystem::path outputDirAbs;
		std::string runId;
		std::string loadSave;
		std::string activeLoadedSave;
		double mainMenuDelaySeconds = 2.5;
		double waitWorldTimeoutSeconds = 90.0;
		uint32_t waitResidentMinModels = 1u;
		bool waitTerrainAtlas = false;
		uint32_t waitStaticMinModels = 0u;
		double waitResidentTimeoutSeconds = 30.0;
		bool restoreSettingsOnFinish = true;
		bool quitWhenDone = true;
		std::vector<AutotestStepConfig> steps;

		Settings savedSettings{};

		bool mainMenuSeen = false;
		std::chrono::steady_clock::time_point mainMenuSeenTime{};
		bool saveLoadRequested = false;
		bool stepLoadSawLoadingMenu = false;
		bool stepConsoleSent = false;
		streamlod::Vec3 stepLoadStartCam{};
		uint32_t stepLoadReadyFrames = 0u;
		std::chrono::steady_clock::time_point phaseStartTime{};
		uint32_t worldReadyFrames = 0u;
		std::size_t currentStepIndex = 0u;
		uint32_t stepSettleFrames = 0u;
		double stepGpuMsSum = 0.0;
		uint32_t stepGpuMsSamples = 0u;
		std::unordered_map<std::string, double> stepPassGpuMsSum;
		std::unordered_map<std::string, uint32_t> stepPassGpuMsSamples;

		json stepResults = json::array();
	};

	void StartAsyncWorldDiscovery(bool forceRescan = false);
	void PollWorldDataAndActivateWorldspace(ID3D11Device* device, ID3D11DeviceContext* ctx);
	void ActivateWorldspace(ID3D11Device* device, ID3D11DeviceContext* ctx, streamlod::WorldspaceId worldspaceId);
	void UpdateEnableParentBitset(ID3D11DeviceContext* ctx, bool forceUpdate);
	struct CellAttachState
	{
		float attachTime = 0.0f;
		float readyTime = -1.0f; // <0 while waiting for live BSFadeNode 3D models to finish loading & fading in
	};

	struct ActiveCellFadeState
	{
		streamlod::ActiveCellGrid terrainCullGrid{};
		CellFadeCB terrainFadeCB{};
		streamlod::ActiveCellGrid depthObjectCullGrid{};
		CellFadeCB depthObjectFadeCB{};
		streamlod::ActiveCellGrid colorObjectCullGrid{};
		CellFadeCB colorObjectFadeCB{};
		bool anyObjectInAttachHandoff = false;
	};

	void BuildActiveCellFadeState(
		const streamlod::ActiveCellGrid& liveGrid,
		float nowTimer,
		ActiveCellFadeState& outState);

	bool CreateQuadAndTestMeshResources(ID3D11Device* device);
	bool CreatePipelineStates(ID3D11Device* device);
	bool CreateVisibilityReadbackResources(ID3D11Device* device);
	void PollVisibilityReadbacks(ID3D11DeviceContext* ctx, uint32_t currentFrame);
	void SubmitVisibilityReadback(
		ID3D11DeviceContext* ctx,
		uint32_t currentFrame,
		bool has3DResident,
		bool drawImpostors,
		bool fromPrepass);
	bool EnsureTestSceneUploaded(ID3D11Device* device);
	void RebuildTestSceneAround(const streamlod::Vec3& anchor);
	streamlod::adapter::ImpostorBakeConfig BuildBakerConfig() const;
	streamlod::adapter::Tree3DConfig BuildTree3DConfig() const;
	streamlod::adapter::TerrainConfig BuildTerrainConfig() const;
	streamlod::adapter::StaticObjectConfig BuildStaticObjectConfig() const;

	void ApplyAutotestSettings(const json& mergedJson);
	void TickAutotest();
	void FinishAutotest(const std::string& status, const std::string& error);

	void RenderWorldPass(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		RE::NiCamera* cam,
		TreePassKind passKind,
		bool reverseZ,
		ID3D11Buffer* perFrameOverride = nullptr,
		bool* outDrewDepth = nullptr,
		bool* outHas3D = nullptr,
		bool* outDrawImpostors = nullptr);
	void RenderTestScenePass(ID3D11Device* device, ID3D11DeviceContext* ctx, RE::NiCamera* cam, bool deferredPass, bool reverseZ);

	ID3D11VertexShader* GetTestVS();
	ID3D11PixelShader* GetTestPS(bool deferredPass, bool reverseZ);
	ID3D11VertexShader* GetTreeImpostorVS();
	ID3D11PixelShader* GetTreeImpostorPS(bool deferredPass, bool reverseZ);
	ID3D11PixelShader* GetTreeImpostorDepthPS(bool reverseZ);
	ID3D11VertexShader* GetTree3DVS();
	ID3D11PixelShader* GetTree3DPS(bool deferredPass, bool reverseZ);
	ID3D11PixelShader* GetTree3DDepthPS(bool reverseZ);
	void ClearPixelShaderCache();

	// GPU pipelines
	streamlod::adapter::GpuCullPipeline treeCullPipeline_{};
	streamlod::adapter::GpuCullPipeline testCullPipeline_{};
	streamlod::adapter::GpuImpostorBaker impostorBaker_{};
	streamlod::adapter::GpuTree3DManager tree3DManager_{};
	streamlod::adapter::GpuTerrainManager terrainManager_{};
	streamlod::adapter::GpuStaticObjectManager staticObjectManager_{};
	streamlod::adapter::GpuDistantLightManager distantLightManager_{};
	streamlod::adapter::GpuDistantVfxManager distantVfxManager_{};
	streamlod::adapter::GpuDistantGrassManager distantGrassManager_{};
	HiZPyramid localHiZ_{};

	// Shared D3D11 resources
	std::unique_ptr<ConstantBuffer> renderParamsCB_;
	std::unique_ptr<ConstantBuffer> cellFadeCB_;
	std::unique_ptr<ConstantBuffer> terrainCellFadeCB_;
	std::unique_ptr<ConstantBuffer> tree3DDrawParamsCB_;
	std::unique_ptr<ConstantBuffer> prepassPerFrameCB_;
	std::unique_ptr<ConstantBuffer> postDeferredPerFrameCB_;
	std::unique_ptr<ConstantBuffer> postDeferredRenderParamsCB_;
	std::unique_ptr<ConstantBuffer> postDeferredCellFadeCB_;
	winrt::com_ptr<ID3D11Buffer> quadIndexBuf_;

	// Zero-stall async GPU visibility readback ring (2-frame maturity, D3D11_MAP_FLAG_DO_NOT_WAIT)
	VisReadbackSlot visReadbackSlots_[kVisReadbackSlots]{};
	uint32_t visReadbackWriteIdx_ = 0u;
	uint32_t lastVisible3D_ = 0u;
	uint32_t lastVisibleImpostors_ = 0u;
	uint32_t lastVisReadbackFrame_ = UINT32_MAX;
	bool lastVisReadbackValid_ = false;
	bool lastVisReadbackFromPrepass_ = false;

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
	winrt::com_ptr<ID3D11RasterizerState> rsBtrStraddleRevZ_;
	winrt::com_ptr<ID3D11RasterizerState> rsBtrStraddleStdZ_;
	winrt::com_ptr<ID3D11BlendState> blendStateOpaque_;
	winrt::com_ptr<ID3D11SamplerState> linearSampler_;
	winrt::com_ptr<ID3D11SamplerState> anisoWrapSampler_;

	// Compiled shaders
	ID3D11VertexShader* testVS_ = nullptr;
	ID3D11PixelShader* testPSDeferred_ = nullptr;
	ID3D11PixelShader* testPSForward_ = nullptr;
	ID3D11VertexShader* treeVS_ = nullptr;
	ID3D11PixelShader* treePSDeferred_ = nullptr;
	ID3D11PixelShader* treePSForward_ = nullptr;
	ID3D11PixelShader* treePSDepth_ = nullptr;
	ID3D11VertexShader* tree3DVS_ = nullptr;
	ID3D11PixelShader* tree3DPSDeferred_ = nullptr;
	ID3D11PixelShader* tree3DPSForward_ = nullptr;
	ID3D11PixelShader* tree3DPSDepth_ = nullptr;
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
	std::vector<uint32_t> activeModelIndices_;
	std::unordered_map<uint32_t, uint32_t> activeModelPlacementCounts_;
	std::vector<streamlod::GpuInstanceData> activeTreeInstances_;
	std::unordered_map<std::string, streamlod::FormId> resolvedBosEditorIds_;
	const streamlod::BosSwapCatalog* resolvedBosSource_ = nullptr;
	streamlod::BosApplyStats activeBosStats_{};
	streamlod::BosApplyStats activeStaticBosStats_{};
	bool worldspaceDirty_ = false;
	bool bakerConfigDirty_ = false;
	bool tree3DConfigDirty_ = false;
	bool terrainConfigDirty_ = false;
	bool staticConfigDirty_ = false;
	bool staticLodSuppressionReady_ = false;

	// Smooth padded active-cell attach-overlap & detach fade tracking
	std::unordered_map<int64_t, CellAttachState> cellAttachStates_;
	std::unordered_map<int64_t, float> cellDetachTimes_;
	bool cellAttachInitialized_ = false;
	int32_t lastGridOriginX_ = 0;
	int32_t lastGridOriginY_ = 0;

	// Per-frame depth-prepass state:
	//   - prepassAttemptedFrame_: guards Main_RenderDepth to run at most once per frame.
	//   - prepassDepthFrame_: frame on which DepthPrepass wrote depth into kMAIN (kept separate
	//     from prepassCullValid_ so even if RenderReflections forces a fresh cull, DeferredColor
	//     still reuses exact timer/dither/cellFade/crossFade state for bit-identical Early-Z!).
	//   - prepassCullFrame_ / prepassCullValid_: whether GPU cull buffers are still intact.
	uint32_t prepassAttemptedFrame_ = UINT32_MAX;
	uint32_t prepassDepthFrame_ = UINT32_MAX;
	uint32_t prepassCullFrame_ = UINT32_MAX;
	bool prepassCullValid_ = false;
	bool prepassStaticCullValid_ = false;
	bool prepassHas3D_ = false;
	bool prepassDrawImpostors_ = false;
	bool prepassHasStatics_ = false;
	float prepassTimer_ = 0.0f;
	uint32_t prepassDitherFrame_ = 0u;
	float prepassCrossFadeStart_ = 0.0f;
	float prepassCrossFadeInvWidth_ = 0.0f;
	float prepassCrossFadeEnd_ = 0.0f;
	streamlod::FrustumPlanes prepassFrustum_{};
	streamlod::ActiveCellGrid prepassActiveGrid_{};
	ActiveCellFadeState prepassFadeState_{};
	bool lastDepthPrepassActive_ = false;
	bool lastPrepassUsedFallbackPerFrame_ = false;
	bool prepassDiagLogged_ = false;
	bool prepassGuardSkipLogged_ = false;
	bool prepassVisReadbackLogged_ = false;
	bool prepassToggleWasEnabled_ = false;

	bool resourcesReady_ = false;
	bool testSceneDirty_ = true;
	bool useCustomAnchor_ = false;
	streamlod::Vec3 customAnchor_{};

	// Live diagnostics
	streamlod::ActiveCellGrid lastActiveGrid_{};
	bool lastHiZValid_ = false;
	bool lastReverseZ_ = false;
	uint32_t lastFrameRendered_ = UINT32_MAX;
	uint32_t lastFrameDrawCalls_ = 0u;
	uint32_t lastTerrainDraws_ = 0u;
	uint32_t lastStaticDraws_ = 0u;
	uint32_t lastTree3DDraws_ = 0u;
	uint32_t lastImpostorDraws_ = 0u;
	uint32_t lastVfxDraws_ = 0u;
	uint32_t lastLightDraws_ = 0u;
	uint32_t lastGrassDraws_ = 0u;
	uint32_t lastDrawCountFrame_ = UINT32_MAX;

	// M6 & M7 runtime state (child-parent compositing, live TerrainShadows feed, Seasons, 3D World Map, Grass LOD)
	bool activeWorldspaceCompositedParent_ = false;
	std::string activeLandWorldspaceEdid_;
	streamlod::Season activeSeason_ = streamlod::Season::Default;
	streamlod::SeasonConfig cachedSeasonConfig_{};
	const streamlod::SeasonSwapCatalog* cachedSeasonConfigSource_ = nullptr;
	uint64_t terrainShadowsFedAtlasGen_ = 0u;
	bool terrainShadowsLiveActive_ = false;
	uint64_t grassInitializedAtlasGen_ = 0u;
	std::vector<streamlod::adapter::GrassBuildingFootprint> activeBuildingFootprints_;

	void SyncTerrainShadowsAndGrassAfterAtlasReady(ID3D11Device* device);
	[[nodiscard]] streamlod::Season ComputeDesiredSeason(const streamlod::SeasonConfig* seasonCfg = nullptr) const noexcept;
	void RenderWorldMapPass(ID3D11Device* device, ID3D11DeviceContext* ctx, RE::NiCamera* cam, bool reverseZ);

	// Quality Presets, DXGI VRAM Telemetry, Runtime Cache Manager & Tabbed UI Helpers
	void ApplyQualityPreset(streamlod::QualityPreset preset);
	[[nodiscard]] streamlod::QualityPresetValues ExtractCurrentPresetValues() const noexcept;
	void MarkPresetCustomIfDiverged() noexcept;
	void RefreshGpuVramInfo(bool force = false);
	void StartAsyncCacheInventoryScan();
	void StartAsyncCachePrune(uint64_t maxDdcBytes);
	void ClearCacheBucket(std::string_view bucket);
	void UpdateAdaptiveLodForFrame(uint32_t currentFrame);
	void DrawGeneralTab();
	void DrawTreesTab();
	void DrawTerrainTab();
	void DrawObjectsTab();
	void DrawWorldAndEffectsTab();
	void DrawCacheAndStatsTab();

	streamlod::host::GpuVramInfo gpuVramInfo_{};
	std::chrono::steady_clock::time_point lastVramPollTime_{};
	bool autoPresetApplied_ = false;
	std::mutex cacheInventoryMutex_;
	streamlod::StreamLodCacheInventory cacheInventory_{};
	std::atomic<bool> cacheInventoryValid_{ false };
	std::atomic<bool> cacheScanInProgress_{ false };
	std::atomic<bool> cacheRescanQueued_{ false };
	std::atomic<bool> cacheClearInProgress_{ false };
	std::atomic<uint32_t> pendingPostClearRebuildMask_{ 0u };
	std::jthread cacheScanThread_;
	std::jthread cacheClearThread_;
	std::string cacheActionStatus_;
	bool confirmClearAllCache_ = false;
	bool startupCachePruneDone_ = false;

	// Adaptive LOD runtime governor (per-frame snapshot shared between DepthPrepass & DeferredColor)
	streamlod::AdaptiveLodController adaptiveLodController_{};
	streamlod::AdaptiveLodOutput adaptiveOut_{};
	uint32_t lastAdaptiveFrame_ = UINT32_MAX;
	std::chrono::steady_clock::time_point lastAdaptiveTime_{};
	bool hasLastAdaptiveTime_ = false;

	// M5 animation previous-frame timer (exact zero-ghosting TAA/DLSS motion vectors)
	// & primary-frame snapshot for RenderPostDeferred()
	float previousTimer_ = 0.0f;
	float currentFrameTimer_ = 0.0f;
	uint32_t lastTimerFrame_ = UINT32_MAX;
	uint32_t postDeferredValidFrame_ = UINT32_MAX;
	streamlod::ActiveCellGrid postDeferredCullGrid_{};
	streamlod::FrustumPlanes postDeferredFrustum_{};
	float postDeferredTimer_ = 0.0f;
	bool postDeferredReverseZ_ = false;
	bool postDeferredPerFrameValid_ = false;
	bool deferredFallbackLogged_ = false;
	bool postDeferredFallbackLogged_ = false;

	// Opt-in automated verification driver (`StreamLOD/autotest.json`)
	AutotestState autotest_{};
};
