#include "StreamLOD.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <unordered_set>

#define I18N_KEY_PREFIX "feature.stream_lod."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	StreamLOD::Settings,
	Enabled,
	EnableTreeImpostors,
	SuppressVanillaTreeLOD,
	ImpostorQualityPreset,
	MaxImpostorSlices,
	MaxBakesPerFrame,
	PrewarmCurrentWorldspace,
	MinTreeSpan,
	ImpostorAlphaCutoff,
	ImpostorParallaxStrength,
	ImpostorFadeInSeconds,
	EnableTestScene,
	TestInstanceCount,
	AnchorTestSceneToWhiterun,
	IncludeCellBeacons,
	DebugColorByCell,
	EnableFrustumCulling,
	EnableActiveCellCulling,
	EnableHiZCulling,
	MaxRenderDistance,
	MinPixelSize,
	OcclusionBias,
	EnableReflectionsPass,
	SuppressVanillaTerrainLOD,
	SuppressVanillaObjectLOD)

namespace
{
constexpr uint32_t kRenderFlagReverseZ = 1u << 0;
constexpr uint32_t kRenderFlagInReflection = 1u << 1;
constexpr uint32_t kEnableParentPollIntervalFrames = 15u;
} // namespace

void StreamLOD::Hooks::Install()
{
	// Hook both BSBatchRenderer::RenderPassImmediately call sites (same verified relocations used by
	// LightLimitFix & TerrainBlending in Bottled-Shaders and upstream Community Shaders) so vanilla
	// `.btt` distant tree billboards are suppressed cleanly in both main world and reflection passes.
	stl::write_thunk_call<RenderPass1>(
		REL::RelocationID(100877, 107667).address() + REL::Relocate(0x1E5, 0xED));
	stl::write_thunk_call<RenderPass2>(
		REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F));
	logger::info("[StreamLOD] Installed native .btt tree LOD suppression hooks");
}

template <int N>
void StreamLOD::Hooks::BSBatchRenderer__RenderPassImmediately<N>::thunk(
	RE::BSRenderPass* a_pass,
	uint32_t a_technique,
	bool a_alphaTest,
	uint32_t a_renderFlags)
{
	auto& self = globals::features::streamLOD;
	if (self.loaded &&
		self.settings.Enabled &&
		self.settings.EnableTreeImpostors &&
		self.settings.SuppressVanillaTreeLOD &&
		!self.settings.EnableTestScene &&
		globals::shaderCache &&
		globals::shaderCache->IsEnabled() &&
		globals::state &&
		globals::state->inWorld &&
		!globals::state->isMapMenuOpen &&
		a_pass &&
		a_pass->shader &&
		a_pass->shader->shaderType.get() == RE::BSShader::Type::DistantTree) {
		// Suppress vanilla .btt tree billboard pass cleanly once StreamLOD impostor slices are resident.
		if (self.treeCullPipeline_.GetInstanceCount() > 0u && self.impostorBaker_.GetResidentSliceCount() > 0u) {
			return;
		}
	}

	func(a_pass, a_technique, a_alphaTest, a_renderFlags);
}

void StreamLOD::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.TestInstanceCount = std::clamp(settings.TestInstanceCount, 100u, 250000u);
	settings.MaxImpostorSlices = std::clamp(settings.MaxImpostorSlices, 64u, 2048u);
	settings.MaxBakesPerFrame = std::clamp(settings.MaxBakesPerFrame, 1u, 8u);
	settings.ImpostorQualityPreset = std::min(settings.ImpostorQualityPreset, 2u);
	testSceneDirty_ = true;
	bakerConfigDirty_ = true;
}

void StreamLOD::SaveSettings(json& o_json)
{
	o_json = settings;
}

void StreamLOD::RestoreDefaultSettings()
{
	settings = {};
	useCustomAnchor_ = false;
	testSceneDirty_ = true;
	bakerConfigDirty_ = true;
}

streamlod::adapter::ImpostorBakeConfig StreamLOD::BuildBakerConfig() const
{
	streamlod::adapter::ImpostorBakeConfig cfg{};
	switch (static_cast<ImpostorQuality>(settings.ImpostorQualityPreset)) {
	case ImpostorQuality::Performance:
		cfg.sheetResolution = 256u;
		cfg.gridDim = 6u;
		break;
	case ImpostorQuality::High:
		cfg.sheetResolution = 1024u;
		cfg.gridDim = 12u;
		break;
	case ImpostorQuality::Balanced:
	default:
		cfg.sheetResolution = 512u;
		cfg.gridDim = 8u;
		break;
	}
	cfg.maxSlices = std::clamp(settings.MaxImpostorSlices, 64u, 2048u);
	cfg.maxBakesPerFrame = std::clamp(settings.MaxBakesPerFrame, 1u, 8u);
	cfg.maxUploadsPerFrame = settings.PrewarmCurrentWorldspace ? 16u : 8u;
	cfg.minTreeSpan = std::max(0.0f, settings.MinTreeSpan);
	cfg.ddcRoot = streamlod::host::GetStreamLODCacheDir() / "DDC";
	return cfg;
}

void StreamLOD::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enable Stream LOD"), &settings.Enabled);

	ImGui::BeginDisabled(!settings.Enabled);

	ImGui::SeparatorText(T(TKEY("m1a_trees"), "Milestone 1a — Octahedral Tree Impostor LOD"));

	ImGui::Checkbox(T(TKEY("enable_tree_impostors"), "Enable Octahedral Tree LOD"), &settings.EnableTreeImpostors);
	ImGui::Checkbox(T(TKEY("suppress_btt"), "Suppress Native Tree LOD (.btt)"), &settings.SuppressVanillaTreeLOD);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("suppress_btt_tooltip"),
							  "Hides Skyrim's native .btt distant tree billboards while StreamLOD impostors are active. Toggle live for instant A/B visual comparison."));
	}

	static constexpr const char* kQualityLabels[] = {
		"Performance (256x256, 6x6 grid)",
		"Balanced (512x512, 8x8 grid)",
		"High (1024x1024, 12x12 grid)"
	};
	int qualityIdx = static_cast<int>(std::min(settings.ImpostorQualityPreset, 2u));
	if (ImGui::Combo(T(TKEY("impostor_quality"), "Impostor Quality"), &qualityIdx, kQualityLabels, 3)) {
		settings.ImpostorQualityPreset = static_cast<uint32_t>(qualityIdx);
		bakerConfigDirty_ = true;
	}

	int maxSlicesInt = static_cast<int>(settings.MaxImpostorSlices);
	if (ImGui::SliderInt(T(TKEY("max_slices"), "Max Unique Tree Slices"), &maxSlicesInt, 64, 1024)) {
		settings.MaxImpostorSlices = static_cast<uint32_t>(maxSlicesInt);
		bakerConfigDirty_ = true;
	}

	int bakesPerFrame = static_cast<int>(settings.MaxBakesPerFrame);
	if (ImGui::SliderInt(T(TKEY("bakes_per_frame"), "Max GPU Bakes / Frame"), &bakesPerFrame, 1, 8)) {
		settings.MaxBakesPerFrame = static_cast<uint32_t>(bakesPerFrame);
	}

	ImGui::Checkbox(T(TKEY("prewarm_worldspace"), "Pre-warm Current Worldspace Faster"), &settings.PrewarmCurrentWorldspace);
	if (ImGui::SliderFloat(T(TKEY("min_tree_span"), "Min Tree Extent (units)"), &settings.MinTreeSpan, 0.0f, 500.0f, "%.0f")) {
		bakerConfigDirty_ = true;
	}
	ImGui::SliderFloat(T(TKEY("alpha_cutoff"), "Impostor Alpha Cutoff"), &settings.ImpostorAlphaCutoff, 0.1f, 0.85f, "%.2f");
	ImGui::SliderFloat(T(TKEY("parallax_strength"), "Depth Parallax Strength"), &settings.ImpostorParallaxStrength, 0.0f, 1.5f, "%.2f");
	ImGui::SliderFloat(T(TKEY("fade_in_sec"), "Slice Fade-In Duration"), &settings.ImpostorFadeInSeconds, 0.05f, 1.5f, "%.2f s");

	if (ImGui::Button(T(TKEY("rescan_plugins"), "Rescan Load Order Now"))) {
		StartAsyncWorldDiscovery(true);
	}

	ImGui::SeparatorText(T(TKEY("culling"), "GPU Culling & Passes"));
	ImGui::Checkbox(T(TKEY("frustum_cull"), "Frustum Culling"), &settings.EnableFrustumCulling);
	ImGui::Checkbox(T(TKEY("active_cell_cull"), "Active 5x5 Cell Handoff Culling"), &settings.EnableActiveCellCulling);
	ImGui::Checkbox(T(TKEY("hiz_cull"), "Hi-Z Occlusion Culling"), &settings.EnableHiZCulling);
	ImGui::SliderFloat(T(TKEY("max_distance"), "Max Render Distance"), &settings.MaxRenderDistance, 8192.0f, 400000.0f, "%.0f");
	ImGui::SliderFloat(T(TKEY("min_pixel_size"), "Min Projected Size"), &settings.MinPixelSize, 0.0f, 16.0f, "%.1f px");
	ImGui::SliderFloat(T(TKEY("occlusion_bias"), "Hi-Z Occlusion Bias"), &settings.OcclusionBias, 0.0f, 0.02f, "%.4f");
	ImGui::Checkbox(T(TKEY("reflections"), "Render in Water Reflections"), &settings.EnableReflectionsPass);
	ImGui::Checkbox(T(TKEY("debug_cell_color"), "Debug Color by Cell Coordinate"), &settings.DebugColorByCell);

	ImGui::SeparatorText(T(TKEY("telemetry"), "Runtime Diagnostics"));
	{
		std::scoped_lock lk(worldDataMutex_);
		ImGui::Text("World Index: %s", scanStatus_.c_str());
		if (worldData_) {
			ImGui::Text("Load Order: %u plugins, %u BSAs, %u PBR rules (%.1f ms, %s)",
				worldData_->pluginsScanned,
				worldData_->bsasMounted,
				worldData_->pbrRulesLoaded,
				worldData_->loadMilliseconds,
				worldData_->loadedFromCache ? "warm cache hit" : "fresh scan");
		}
	}

	if (activeWorldspaceId_ != streamlod::kInvalidFormId) {
		ImGui::Text("Active Worldspace: %s (0x%08X) — %u tree instances (%zu EnableParent refs)",
			activeWorldspaceName_.empty() ? "<unnamed>" : activeWorldspaceName_.c_str(),
			activeWorldspaceId_,
			treeCullPipeline_.GetInstanceCount(),
			enableParentLinks_.size());
	} else {
		ImGui::Text("Active Worldspace: none (interior or menu)");
	}

	const auto bStats = impostorBaker_.GetStats();
	ImGui::Text("Impostor Atlas: %u / %u resident (%u DDC hits, %u GPU baked, %u skipped) | %ux%u %ux%u (cap %u)",
		bStats.residentSlices,
		bStats.totalModelsQueued,
		bStats.cacheHits,
		bStats.bakedOnGpu,
		bStats.skippedSmallOrEmpty,
		bStats.sheetResolution,
		bStats.sheetResolution,
		bStats.gridDim,
		bStats.gridDim,
		bStats.arraySliceCapacity);
	if (bStats.pendingPrepare + bStats.pendingGpuBake + bStats.pendingCompress + bStats.pendingUpload > 0u) {
		ImGui::Text("Streaming Queue: prep=%u, gpuBake=%u, compress=%u, upload=%u",
			bStats.pendingPrepare, bStats.pendingGpuBake, bStats.pendingCompress, bStats.pendingUpload);
	}

	ImGui::Text("Depth: %s | Hi-Z: %s",
		lastReverseZ_ ? "Reverse-Z" : "Standard-Z",
		lastHiZValid_ ? "Active" : "Inactive");
	if (lastActiveGrid_.valid) {
		ImGui::Text("Active Grid: origin (%d, %d), %ux%u (%u attached)",
			lastActiveGrid_.originCellX,
			lastActiveGrid_.originCellY,
			lastActiveGrid_.gridLength,
			lastActiveGrid_.gridLength,
			lastActiveGrid_.AttachedCount());
	}

	if (ImGui::CollapsingHeader(T(TKEY("m0_poc"), "Milestone 0 — 10k Test Mesh Diagnostics"))) {
		if (ImGui::Checkbox(T(TKEY("enable_test_scene"), "Override with 10k Test Meshes"), &settings.EnableTestScene)) {
			if (settings.EnableTestScene) testSceneDirty_ = true;
		}
		int countInt = static_cast<int>(settings.TestInstanceCount);
		if (ImGui::SliderInt(T(TKEY("test_instance_count"), "Test Instance Count"), &countInt, 100, 50000)) {
			settings.TestInstanceCount = static_cast<uint32_t>(std::max(100, countInt));
			testSceneDirty_ = true;
		}
		if (ImGui::Checkbox(T(TKEY("anchor_whiterun"), "Anchor to Whiterun Tundra"), &settings.AnchorTestSceneToWhiterun)) {
			useCustomAnchor_ = false;
			testSceneDirty_ = true;
		}
		if (ImGui::Checkbox(T(TKEY("include_beacons"), "Include 9x9 Cell Center Beacons"), &settings.IncludeCellBeacons)) {
			testSceneDirty_ = true;
		}
		if (ImGui::Button(T(TKEY("recenter_player"), "Recenter Test Meshes Around Camera"))) {
			if (auto* cam = RE::Main::WorldRootCamera()) {
				const auto& p = cam->world.translate;
				RebuildTestSceneAround({ p.x, p.y, p.z - 120.0f });
			}
		}
	}

	ImGui::EndDisabled();
}

void StreamLOD::SetupResources()
{
	auto* device = globals::d3d::device;
	if (!device) {
		return;
	}

	renderParamsCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<RenderParamsCB>(),
		"StreamLOD::RenderParamsCB");

	treeCullPipeline_.SetupResources();
	testCullPipeline_.SetupResources();
	impostorBaker_.SetupResources(BuildBakerConfig());
	localHiZ_.SetupResources();

	const bool meshOk = CreateQuadAndTestMeshResources(device);
	const bool statesOk = CreatePipelineStates(device);
	resourcesReady_ = meshOk && statesOk;
	testSceneDirty_ = true;

	logger::info("[StreamLOD] SetupResources complete (ready={})", resourcesReady_);
}

void StreamLOD::Reset()
{
	// HiZPyramid resizes automatically on resolution change.
}

void StreamLOD::ClearShaderCache()
{
	treeCullPipeline_.ClearShaderCache();
	testCullPipeline_.ClearShaderCache();
	impostorBaker_.ClearShaderCache();
	localHiZ_.ClearShaderCache();

	auto releasePtr = [](auto*& p) {
		if (p) {
			p->Release();
			p = nullptr;
		}
	};
	releasePtr(testVS_);
	releasePtr(testPSDeferred_);
	releasePtr(testPSForward_);
	releasePtr(treeVS_);
	releasePtr(treePSDeferred_);
	releasePtr(treePSForward_);
}

void StreamLOD::PostPostLoad()
{
	Hooks::Install();
}

void StreamLOD::DataLoaded()
{
	if (!loaded) {
		return;
	}
	StartAsyncWorldDiscovery(false);
}

void StreamLOD::ReflectionsPrepass()
{
	// Reflections execute in RenderReflections() while reflection cubemap targets are bound.
}

void StreamLOD::StartAsyncWorldDiscovery(bool forceRescan)
{
	if (scanInProgress_.exchange(true)) {
		return;
	}

	// Capture exact active plugin list from Skyrim's live TESDataHandler on the main thread.
	const std::filesystem::path dataDir = "Data";
	const std::filesystem::path cacheDir = streamlod::host::GetStreamLODCacheDir();
	const std::filesystem::path indexPath = cacheDir / "world_index.bin";
	std::vector<streamlod::PluginSlot> liveSlots = streamlod::host::ReadLiveLoadOrder(dataDir);

	{
		std::scoped_lock lk(worldDataMutex_);
		scanStatus_ = std::format("Scanning {} active plugins in background...", liveSlots.size());
	}

	if (scanThread_.joinable()) {
		scanThread_.join();
	}

	scanThread_ = std::jthread([this, dataDir, indexPath, liveSlots = std::move(liveSlots), forceRescan](std::stop_token) {
		const auto t0 = std::chrono::steady_clock::now();
		auto bundle = std::make_shared<WorldDataBundle>();

		try {
			const auto stamps = streamlod::PluginScanner::CollectPluginStamps(liveSlots);
			const streamlod::ContentHash liveFingerprint = streamlod::ComputeLoadOrderFingerprint(stamps);

			bool loadedFromCache = false;
			if (!forceRescan) {
				if (auto cached = streamlod::WorldIndex::LoadFromFile(indexPath)) {
					if (cached->loadOrderFingerprint == liveFingerprint) {
						bundle->index = std::move(*cached);
						loadedFromCache = true;
					}
				}
			}

			if (!loadedFromCache) {
				streamlod::PluginScanner scanner;
				streamlod::PluginScanOptions opts{};
				opts.scanTrees = true;
				auto scan = scanner.ScanLoadOrder(dataDir, liveSlots, opts);
				if (scan.ok) {
					bundle->index = std::move(scan.index);
					(void)bundle->index.SaveToFile(indexPath);
				}
			}

			std::vector<std::string> pluginNames;
			pluginNames.reserve(liveSlots.size());
			for (const auto& s : liveSlots) {
				pluginNames.push_back(s.name);
			}

			auto vfs = std::make_shared<streamlod::VirtualFileSystem>();
			const std::uint32_t bsasMounted = vfs->AutoMountDataDirectory(dataDir, pluginNames);
			auto pbrCatalog = std::make_shared<streamlod::TruePbrCatalog>(
				streamlod::TruePbrCatalog::LoadFromVfs(*vfs));

			const auto t1 = std::chrono::steady_clock::now();
			bundle->vfs = std::move(vfs);
			bundle->pbrCatalog = std::move(pbrCatalog);
			bundle->loadedFromCache = loadedFromCache;
			bundle->pluginsScanned = static_cast<uint32_t>(liveSlots.size());
			bundle->bsasMounted = bsasMounted;
			bundle->pbrRulesLoaded = static_cast<uint32_t>(bundle->pbrCatalog->RuleCount());
			bundle->loadMilliseconds = std::chrono::duration<double, std::milli>(t1 - t0).count();

			{
				std::scoped_lock lk(worldDataMutex_);
				worldData_ = bundle;
				scanStatus_ = std::format("Ready ({} worldspaces, {} TREE models)",
					bundle->index.worldspaces.size(),
					bundle->index.models.size());
			}
			activeWorldspaceId_ = streamlod::kInvalidFormId; // Trigger activation on next exterior frame

			logger::info(
				"[StreamLOD] World discovery complete ({}, {:.1f} ms): {} plugins, {} BSAs, {} PBR rules, {} worldspaces, {} TREE models",
				loadedFromCache ? "warm world_index.bin hit" : "fresh TES4 scan",
				bundle->loadMilliseconds,
				bundle->pluginsScanned,
				bundle->bsasMounted,
				bundle->pbrRulesLoaded,
				bundle->index.worldspaces.size(),
				bundle->index.models.size());
		} catch (const std::exception& ex) {
			std::scoped_lock lk(worldDataMutex_);
			scanStatus_ = std::string("Scan failed: ") + ex.what();
			logger::error("[StreamLOD] Background world discovery failed: {}", ex.what());
		}

		scanInProgress_.store(false, std::memory_order_release);
	});
}

void StreamLOD::PollWorldDataAndActivateWorldspace(ID3D11Device* device, ID3D11DeviceContext* ctx)
{
	const streamlod::WorldspaceId currentWs = streamlod::host::GetActiveWorldspaceId();
	if (currentWs == streamlod::kInvalidFormId) {
		return;
	}
	if (currentWs == activeWorldspaceId_ && !bakerConfigDirty_) {
		return;
	}

	std::shared_ptr<WorldDataBundle> bundle;
	{
		std::scoped_lock lk(worldDataMutex_);
		bundle = worldData_;
	}
	if (!bundle) {
		return;
	}

	bakerConfigDirty_ = false;
	ActivateWorldspace(device, ctx, currentWs);
}

void StreamLOD::ActivateWorldspace(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	streamlod::WorldspaceId worldspaceId)
{
	std::shared_ptr<WorldDataBundle> bundle;
	{
		std::scoped_lock lk(worldDataMutex_);
		bundle = worldData_;
	}
	if (!bundle || !device || !ctx) {
		return;
	}

	activeWorldspaceId_ = worldspaceId;
	activeWorldspaceName_.clear();
	enableParentLinks_.clear();
	visibilityBitsCPU_.clear();
	visibilityBitsBuf_.reset();

	const streamlod::WorldspaceSection* ws = bundle->index.FindWorldspace(worldspaceId);
	if (!ws || ws->placements.empty()) {
		logger::info("[StreamLOD] Worldspace 0x{:08X} has no indexed trees", worldspaceId);
		return;
	}

	activeWorldspaceName_ = ws->editorId;

	std::vector<streamlod::GpuInstanceData> instances;
	instances.reserve(ws->placements.size());
	std::unordered_set<uint32_t> uniqueModelSet;
	std::vector<uint32_t> activeModelIndices;

	for (const streamlod::WorldPlacement& pl : ws->placements) {
		if ((pl.flags & static_cast<uint16_t>(streamlod::PlacementFlags::Deleted)) != 0u) {
			continue;
		}
		const bool initDisabled =
			(pl.flags & static_cast<uint16_t>(streamlod::PlacementFlags::InitiallyDisabled)) != 0u;
		if (initDisabled && pl.enableParentFormId == streamlod::kInvalidFormId) {
			continue;
		}

		const uint32_t instIdx = static_cast<uint32_t>(instances.size());

		streamlod::GpuInstanceData gpu{};
		gpu.posX = pl.position.x;
		gpu.posY = pl.position.y;
		gpu.posZ = pl.position.z;
		gpu.scale = pl.scale;
		gpu.rotZ = pl.rotation.z;
		gpu.boundRadius = 256.0f;
		gpu.modelIndex = pl.modelIndex;
		gpu.flags = streamlod::InstanceFlags::Active | streamlod::InstanceFlags::IsTreeImpostor;
		if (pl.enableParentFormId != streamlod::kInvalidFormId) {
			gpu.flags |= streamlod::InstanceFlags::HasEnableParent;
			EnableParentLink link{};
			link.instanceIndex = instIdx;
			link.refFormId = pl.refFormId;
			link.enableParentFormId = pl.enableParentFormId;
			link.opposite =
				(pl.flags & static_cast<uint16_t>(streamlod::PlacementFlags::EnableParentOpposite)) != 0u;
			link.initiallyDisabled = initDisabled;
			enableParentLinks_.push_back(link);
		}
		gpu.colorR = 1.0f;
		gpu.colorG = 1.0f;
		gpu.colorB = 1.0f;
		gpu.fadeParam = 1.0f;
		instances.push_back(gpu);

		if (uniqueModelSet.insert(pl.modelIndex).second) {
			activeModelIndices.push_back(pl.modelIndex);
		}
	}

	if (instances.empty()) {
		return;
	}

	// Upload flat worldspace tree buffer (6 indices per billboard quad).
	if (!treeCullPipeline_.UploadInstances(device, instances, 6u)) {
		return;
	}

	// Allocate dynamic GPU visibility bitset (1 bit per tree instance, default all 1 = visible).
	const uint32_t wordCount = (static_cast<uint32_t>(instances.size()) + 31u) / 32u;
	visibilityBitsCPU_.assign(wordCount, 0xFFFFFFFFu);
	{
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = wordCount * static_cast<UINT>(sizeof(uint32_t));
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bd.StructureByteStride = sizeof(uint32_t);
		try {
			visibilityBitsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::EnableVisibilityBits");
			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = wordCount;
			visibilityBitsBuf_->CreateSRV(sd);
		} catch (...) {
			visibilityBitsBuf_.reset();
		}
	}

	UpdateEnableParentBitset(ctx, true);

	// Kick off budgeted async DDC lookup + GPU octahedral baking for all unique trees in this worldspace!
	(void)impostorBaker_.BeginWorldspaceModels(
		device,
		bundle->vfs,
		bundle->pbrCatalog,
		bundle->index.models,
		activeModelIndices,
		BuildBakerConfig());

	logger::info(
		"[StreamLOD] Activated worldspace '{}' (0x{:08X}): {} trees, {} unique TREE models, {} EnableParent links",
		activeWorldspaceName_,
		worldspaceId,
		instances.size(),
		activeModelIndices.size(),
		enableParentLinks_.size());
}

void StreamLOD::UpdateEnableParentBitset(ID3D11DeviceContext* ctx, bool forceUpdate)
{
	if (!ctx || !visibilityBitsBuf_ || visibilityBitsCPU_.empty()) {
		return;
	}

	const uint32_t frame = globals::game::graphicsState ? globals::game::graphicsState->frameCount : 0u;
	if (!forceUpdate &&
		lastEnableParentPollFrame_ != UINT32_MAX &&
		(frame - lastEnableParentPollFrame_) < kEnableParentPollIntervalFrames) {
		return;
	}
	lastEnableParentPollFrame_ = frame;

	bool changed = forceUpdate;
	for (const EnableParentLink& link : enableParentLinks_) {
		bool visible = !link.initiallyDisabled;

		if (auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(link.refFormId)) {
			visible = !ref->IsDisabled() && !ref->IsDeleted();
		} else if (auto* parentRef = RE::TESForm::LookupByID<RE::TESObjectREFR>(link.enableParentFormId)) {
			const bool parentEnabled = !parentRef->IsDisabled() && !parentRef->IsDeleted();
			visible = link.opposite ? !parentEnabled : parentEnabled;
		}

		const uint32_t wordIdx = link.instanceIndex >> 5u;
		const uint32_t bitMask = 1u << (link.instanceIndex & 31u);
		const bool wasVisible = (visibilityBitsCPU_[wordIdx] & bitMask) != 0u;
		if (visible != wasVisible) {
			if (visible) {
				visibilityBitsCPU_[wordIdx] |= bitMask;
			} else {
				visibilityBitsCPU_[wordIdx] &= ~bitMask;
			}
			changed = true;
		}
	}

	if (changed) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(ctx->Map(visibilityBitsBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
			std::memcpy(mapped.pData, visibilityBitsCPU_.data(), visibilityBitsCPU_.size() * sizeof(uint32_t));
			ctx->Unmap(visibilityBitsBuf_->resource.get(), 0u);
		}
	}
}

void StreamLOD::RebuildTestSceneAround(const streamlod::Vec3& anchor)
{
	customAnchor_ = anchor;
	useCustomAnchor_ = true;
	settings.AnchorTestSceneToWhiterun = false;
	testSceneDirty_ = true;
}

bool StreamLOD::CreateQuadAndTestMeshResources(ID3D11Device* device)
{
	// 1. Unit billboard quad 6-index buffer for Milestone 1a octahedral impostors.
	{
		static constexpr uint16_t kQuadIndices[6] = { 0u, 1u, 2u, 2u, 1u, 3u };
		D3D11_BUFFER_DESC ibd{};
		ibd.ByteWidth = sizeof(kQuadIndices);
		ibd.Usage = D3D11_USAGE_IMMUTABLE;
		ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		D3D11_SUBRESOURCE_DATA init{ kQuadIndices, 0, 0 };
		if (FAILED(device->CreateBuffer(&ibd, &init, quadIndexBuf_.put())) || !quadIndexBuf_) {
			return false;
		}
		Util::SetResourceName(quadIndexBuf_.get(), "StreamLOD::ImpostorQuadIndices");
	}

	// 2. Milestone 0 stylized 3D pine test mesh buffers.
	const streamlod::TestMeshGeometry mesh = streamlod::GenerateStylizedPineTestMesh();
	if (mesh.vertices.empty() || mesh.indices.empty()) {
		return false;
	}

	testMeshVerticesBuf_.reset();
	testMeshIndexBuf_ = nullptr;
	testMeshIndexCount_ = 0u;

	{
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = static_cast<UINT>(mesh.vertices.size() * sizeof(streamlod::TestMeshVertex));
		bd.Usage = D3D11_USAGE_IMMUTABLE;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bd.StructureByteStride = sizeof(streamlod::TestMeshVertex);

		D3D11_SUBRESOURCE_DATA init{ mesh.vertices.data(), 0, 0 };
		try {
			testMeshVerticesBuf_ = std::make_unique<Buffer>(bd, &init, "StreamLOD::TestMeshVertices");
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = DXGI_FORMAT_UNKNOWN;
			srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srv.Buffer.NumElements = static_cast<UINT>(mesh.vertices.size());
			testMeshVerticesBuf_->CreateSRV(srv);
		} catch (...) {
			return false;
		}
	}

	{
		D3D11_BUFFER_DESC ibd{};
		ibd.ByteWidth = static_cast<UINT>(mesh.indices.size() * sizeof(uint16_t));
		ibd.Usage = D3D11_USAGE_IMMUTABLE;
		ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		D3D11_SUBRESOURCE_DATA init{ mesh.indices.data(), 0, 0 };
		if (FAILED(device->CreateBuffer(&ibd, &init, testMeshIndexBuf_.put())) || !testMeshIndexBuf_) {
			return false;
		}
		Util::SetResourceName(testMeshIndexBuf_.get(), "StreamLOD::TestMeshIndices");
	}

	testMeshIndexCount_ = static_cast<uint32_t>(mesh.indices.size());
	return true;
}

bool StreamLOD::CreatePipelineStates(ID3D11Device* device)
{
	{
		D3D11_DEPTH_STENCIL_DESC ds{};
		ds.DepthEnable = TRUE;
		ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, dsStateStandardZ_.put()))) return false;
		Util::SetResourceName(dsStateStandardZ_.get(), "StreamLOD::DS_StandardZ");

		ds.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, dsStateReverseZ_.put()))) return false;
		Util::SetResourceName(dsStateReverseZ_.get(), "StreamLOD::DS_ReverseZ");
	}
	{
		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		rs.CullMode = D3D11_CULL_BACK;
		rs.FrontCounterClockwise = TRUE;
		rs.DepthClipEnable = TRUE;
		if (FAILED(device->CreateRasterizerState(&rs, rsStateSolid_.put()))) return false;

		rs.CullMode = D3D11_CULL_NONE;
		if (FAILED(device->CreateRasterizerState(&rs, rsStateDoubleSided_.put()))) return false;
	}
	{
		D3D11_BLEND_DESC bs{};
		bs.RenderTarget[0].BlendEnable = FALSE;
		bs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(device->CreateBlendState(&bs, blendStateOpaque_.put()))) return false;
	}
	{
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxAnisotropy = 1;
		sd.MinLOD = 0.0f;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&sd, linearSampler_.put()))) return false;
	}
	return true;
}

bool StreamLOD::EnsureTestSceneUploaded(ID3D11Device* device)
{
	if (!testSceneDirty_ && testCullPipeline_.GetInstanceCount() > 0u) {
		return true;
	}
	if (!device || testMeshIndexCount_ == 0u) {
		return false;
	}

	streamlod::TestSceneConfig cfg{};
	cfg.instanceCount = std::clamp(settings.TestInstanceCount, 100u, 250000u);
	cfg.includeCellGridBeacons = settings.IncludeCellBeacons;

	if (useCustomAnchor_) {
		cfg.anchorPos = customAnchor_;
	} else if (!settings.AnchorTestSceneToWhiterun) {
		if (auto* cam = RE::Main::WorldRootCamera()) {
			cfg.anchorPos = { cam->world.translate.x, cam->world.translate.y, cam->world.translate.z - 120.0f };
		}
	}

	const auto instances = streamlod::GenerateTestSceneInstances(cfg);
	if (!testCullPipeline_.UploadInstances(device, instances, testMeshIndexCount_)) {
		return false;
	}
	testSceneDirty_ = false;
	return true;
}

void StreamLOD::ClearPixelShaderCache()
{
	auto releasePtr = [](auto*& p) {
		if (p) {
			p->Release();
			p = nullptr;
		}
	};
	releasePtr(testPSDeferred_);
	releasePtr(testPSForward_);
	releasePtr(treePSDeferred_);
	releasePtr(treePSForward_);
}

ID3D11VertexShader* StreamLOD::GetTestVS()
{
	if (!testVS_) {
		testVS_ = static_cast<ID3D11VertexShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\StreamLODTest.hlsl", {}, "vs_5_0"));
	}
	return testVS_;
}

ID3D11PixelShader* StreamLOD::GetTestPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? testPSDeferred_ : testPSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		streamlod::host::AppendHostShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\StreamLODTest.hlsl", defines, "ps_5_0"));
	}
	return slot;
}

ID3D11VertexShader* StreamLOD::GetTreeImpostorVS()
{
	if (!treeVS_) {
		treeVS_ = static_cast<ID3D11VertexShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\TreeImpostor.hlsl", {}, "vs_5_0"));
	}
	return treeVS_;
}

ID3D11PixelShader* StreamLOD::GetTreeImpostorPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? treePSDeferred_ : treePSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		streamlod::host::AppendHostShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			Util::CompileShader(L"Data\\Shaders\\StreamLOD\\TreeImpostor.hlsl", defines, "ps_5_0"));
	}
	return slot;
}

void StreamLOD::RenderDeferred()
{
	if (!loaded || !resourcesReady_ || !settings.Enabled) {
		return;
	}
	if (!globals::shaderCache->IsEnabled() || !globals::state->inWorld || Util::IsInterior() || globals::state->isMapMenuOpen) {
		return;
	}

	auto* device = globals::d3d::device;
	auto* ctx = globals::d3d::context;
	auto* cam = RE::Main::WorldRootCamera();
	if (!device || !ctx || !cam) {
		return;
	}

	const bool reverseZ = streamlod::host::IsReverseZActive();
	lastReverseZ_ = reverseZ;

	if (settings.EnableTestScene) {
		RenderTestScenePass(device, ctx, cam, true, reverseZ);
	} else if (settings.EnableTreeImpostors) {
		PollWorldDataAndActivateWorldspace(device, ctx);
		RenderTreeImpostorsPass(device, ctx, cam, true, reverseZ);
	}
}

void StreamLOD::RenderReflections(RE::NiCamera* reflectionCamera)
{
	if (!loaded || !resourcesReady_ || !settings.Enabled || !settings.EnableReflectionsPass) {
		return;
	}
	if (!globals::shaderCache->IsEnabled() || Util::IsInterior() || globals::state->isMapMenuOpen) {
		return;
	}

	auto* device = globals::d3d::device;
	auto* ctx = globals::d3d::context;
	auto* cam = reflectionCamera ? reflectionCamera : RE::Main::WorldRootCamera();
	if (!device || !ctx || !cam) {
		return;
	}

	const bool reverseZ = streamlod::host::IsReverseZActive();
	if (settings.EnableTestScene) {
		RenderTestScenePass(device, ctx, cam, false, reverseZ);
	} else if (settings.EnableTreeImpostors) {
		RenderTreeImpostorsPass(device, ctx, cam, false, reverseZ);
	}
}

void StreamLOD::RenderTreeImpostorsPass(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	RE::NiCamera* cam,
	bool deferredPass,
	bool reverseZ)
{
	if (treeCullPipeline_.GetInstanceCount() == 0u || !impostorBaker_.IsReady() || !quadIndexBuf_) {
		return;
	}

	// Only tick GPU baking / uploads & EnableParent polling during the primary deferred pass (once per frame).
	if (deferredPass) {
		const uint32_t bakesBudget = settings.PrewarmCurrentWorldspace
			? std::max(4u, settings.MaxBakesPerFrame)
			: std::clamp(settings.MaxBakesPerFrame, 1u, 8u);
		const uint32_t uploadsBudget = settings.PrewarmCurrentWorldspace ? 16u : 8u;
		impostorBaker_.Tick(device, ctx, globals::state->timer, bakesBudget, uploadsBudget);
		UpdateEnableParentBitset(ctx, false);
	}

	ID3D11VertexShader* vs = GetTreeImpostorVS();
	ID3D11PixelShader* ps = GetTreeImpostorPS(deferredPass, reverseZ);
	if (!vs || !ps || !impostorBaker_.GetModelMetaSRV()) {
		return;
	}

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, deferredPass ? "StreamLOD::TreesDeferred" : "StreamLOD::TreesReflections");
	if (deferredPass && globals::state->frameAnnotations) {
		globals::state->BeginPerfEvent("StreamLOD::TreesDeferred");
	}

	streamlod::host::ScopedD3D11StateGuard stateGuard(ctx);

	const streamlod::ActiveCellGrid activeCells = streamlod::host::ReadActiveCellGrid();
	const streamlod::FrustumPlanes frustum = streamlod::host::ComputeWorldCameraFrustum(*cam, 256.0f);
	const auto& vf = cam->GetRuntimeData2().viewFrustum;
	const auto [screenW, screenH] = globals::game::renderer->GetScreenSize();
	const float projScale = deferredPass
		? (screenH / (2.0f * std::max(0.01f, std::abs(vf.fTop))))
		: 256.0f;

	const streamlod::host::HiZSnapshot hiZ = deferredPass
		? streamlod::host::AcquireHiZPyramid(localHiZ_, device, ctx, settings.EnableHiZCulling)
		: streamlod::host::HiZSnapshot{};

	if (deferredPass) {
		lastActiveGrid_ = activeCells;
		lastHiZValid_ = hiZ.valid;
	}

	streamlod::adapter::CullDispatchInput cullInput{};
	cullInput.frustum = frustum;
	cullInput.activeCells = activeCells;
	cullInput.hiZ = hiZ;
	cullInput.modelMetaSRV = impostorBaker_.GetModelMetaSRV();
	cullInput.enableVisibilitySRV = visibilityBitsBuf_ ? visibilityBitsBuf_->srv.get() : nullptr;
	cullInput.maxRenderDistance = settings.MaxRenderDistance;
	cullInput.minRenderDistance = 0.0f;
	cullInput.projScale = projScale;
	cullInput.minPixelSize = deferredPass ? settings.MinPixelSize : std::max(2.0f, settings.MinPixelSize);
	cullInput.occlusionBias = settings.OcclusionBias;
	cullInput.enableFrustumCull = settings.EnableFrustumCulling;
	cullInput.enableActiveCellCull = settings.EnableActiveCellCulling;
	cullInput.reverseZ = reverseZ;

	bool culled = false;
	{
		if (deferredPass) globals::profiler->BeginPass("StreamLOD::TreeCull");
		culled = treeCullPipeline_.DispatchCull(ctx, cullInput);
		if (deferredPass) globals::profiler->EndPass();
	}

	if (culled) {
		const streamlod::host::WeatherFogSnapshot fog = streamlod::host::ReadWeatherFogParams();
		const auto bakerStats = impostorBaker_.GetStats();

		RenderParamsCB rcb{};
		rcb.fogNearColor[0] = fog.nearColor[0];
		rcb.fogNearColor[1] = fog.nearColor[1];
		rcb.fogNearColor[2] = fog.nearColor[2];
		rcb.fogNearColor[3] = fog.valid ? 1.0f : 0.0f;
		rcb.fogFarColor[0] = fog.farColor[0];
		rcb.fogFarColor[1] = fog.farColor[1];
		rcb.fogFarColor[2] = fog.farColor[2];
		rcb.fogFarColor[3] = settings.DebugColorByCell ? 1.0f : 0.0f;
		for (int i = 0; i < 4; ++i) rcb.fogParam[i] = fog.fogParam[i];
		rcb.activeGridOriginX = activeCells.originCellX;
		rcb.activeGridOriginY = activeCells.originCellY;
		rcb.activeGridLength = activeCells.gridLength;
		rcb.flags = (reverseZ ? kRenderFlagReverseZ : 0u) | (deferredPass ? 0u : kRenderFlagInReflection);
		rcb.impostorTuning[0] = settings.ImpostorAlphaCutoff;
		rcb.impostorTuning[1] = settings.ImpostorParallaxStrength;
		rcb.impostorTuning[2] = settings.ImpostorFadeInSeconds;
		rcb.impostorTuning[3] = static_cast<float>(std::max(64u, bakerStats.sheetResolution));
		renderParamsCB_->Update(rcb);

		if (deferredPass) {
			streamlod::host::BindDeferredGBufferTargets(ctx);
			const float2 renderSize = Util::ConvertToDynamic({ static_cast<float>(screenW), static_cast<float>(screenH) });
			D3D11_VIEWPORT vp{ 0.0f, 0.0f, std::max(1.0f, renderSize.x), std::max(1.0f, renderSize.y), 0.0f, 1.0f };
			ctx->RSSetViewports(1, &vp);
		}

		const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		const bool manualReverseDS = reverseZ && !streamlod::host::HostAutoFlipsDepthStencilState();
		ctx->OMSetBlendState(blendStateOpaque_.get(), blendFactor, 0xFFFFFFFFu);
		ctx->OMSetDepthStencilState(manualReverseDS ? dsStateReverseZ_.get() : dsStateStandardZ_.get(), 0u);
		ctx->RSSetState(rsStateDoubleSided_.get());

		ctx->IASetInputLayout(nullptr);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->IASetIndexBuffer(quadIndexBuf_.get(), DXGI_FORMAT_R16_UINT, 0u);

		ID3D11Buffer* renderCB[1]{ renderParamsCB_->CB() };
		ID3D11Buffer* sharedCB[1]{ globals::state->sharedDataCB->CB() };
		ID3D11Buffer* perFrameCB[1]{ *globals::game::perFrame.get() };
		ID3D11Buffer* hostPSCBs[3]{
			globals::state->permutationCB->CB(),
			globals::state->sharedDataCB->CB(),
			globals::state->featureDataCB->CB()
		};
		ID3D11ShaderResourceView* vsSRVs[3]{
			treeCullPipeline_.GetInstancesSRV(),
			treeCullPipeline_.GetVisibleIndicesSRV(),
			impostorBaker_.GetModelMetaSRV()
		};
		ID3D11ShaderResourceView* psSRVs[3]{
			impostorBaker_.GetAlbedoArraySRV(),
			impostorBaker_.GetNormalRoughArraySRV(),
			impostorBaker_.GetDepthArraySRV()
		};
		ID3D11SamplerState* psSamplers[1]{ linearSampler_.get() };

		ctx->VSSetShader(vs, nullptr, 0);
		ctx->VSSetConstantBuffers(0, 1, renderCB);
		ctx->VSSetConstantBuffers(5, 1, sharedCB);
		ctx->VSSetConstantBuffers(12, 1, perFrameCB);
		ctx->VSSetShaderResources(0, 3, vsSRVs);

		ctx->PSSetShader(ps, nullptr, 0);
		ctx->PSSetConstantBuffers(0, 1, renderCB);
		ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
		ctx->PSSetConstantBuffers(12, 1, perFrameCB);
		ctx->PSSetShaderResources(0, 3, psSRVs);
		ctx->PSSetSamplers(0, 1, psSamplers);

		// 1 DrawIndexedInstancedIndirect call draws ALL visible distant trees across the entire worldspace!
		{
			if (deferredPass) globals::profiler->BeginPass("StreamLOD::TreeDraw");
			ctx->DrawIndexedInstancedIndirect(treeCullPipeline_.GetIndirectArgsBuffer(), 0u);
			if (deferredPass) globals::profiler->EndPass();
		}

		ID3D11ShaderResourceView* nullSRVs[3]{ nullptr, nullptr, nullptr };
		ctx->VSSetShaderResources(0, 3, nullSRVs);
		ctx->PSSetShaderResources(0, 3, nullSRVs);
		if (deferredPass) {
			lastFrameRendered_ = globals::game::graphicsState ? globals::game::graphicsState->frameCount : 0u;
		}
	}

	if (deferredPass && globals::game::stateUpdateFlags) {
		globals::game::stateUpdateFlags->set(
			RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET,
			RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND,
			RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_RASTER_CULL_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC,
			RE::BSGraphics::ShaderFlags::DIRTY_PRIMITIVE_TOPO);
	}

	if (deferredPass && globals::state->frameAnnotations) {
		globals::state->EndPerfEvent();
	}
}

void StreamLOD::RenderTestScenePass(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	RE::NiCamera* cam,
	bool deferredPass,
	bool reverseZ)
{
	if (!testMeshVerticesBuf_ || !testMeshIndexBuf_ || !EnsureTestSceneUploaded(device)) {
		return;
	}

	ID3D11VertexShader* vs = GetTestVS();
	ID3D11PixelShader* ps = GetTestPS(deferredPass, reverseZ);
	if (!vs || !ps) {
		return;
	}

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, deferredPass ? "StreamLOD::TestDeferred" : "StreamLOD::TestReflections");
	if (deferredPass && globals::state->frameAnnotations) {
		globals::state->BeginPerfEvent("StreamLOD::TestDeferred");
	}

	streamlod::host::ScopedD3D11StateGuard stateGuard(ctx);

	const streamlod::ActiveCellGrid activeCells = streamlod::host::ReadActiveCellGrid();
	const streamlod::FrustumPlanes frustum = streamlod::host::ComputeWorldCameraFrustum(*cam, 128.0f);
	const auto& vf = cam->GetRuntimeData2().viewFrustum;
	const auto [screenW, screenH] = globals::game::renderer->GetScreenSize();
	const float projScale = deferredPass
		? (screenH / (2.0f * std::max(0.01f, std::abs(vf.fTop))))
		: 256.0f;

	const streamlod::host::HiZSnapshot hiZ = deferredPass
		? streamlod::host::AcquireHiZPyramid(localHiZ_, device, ctx, settings.EnableHiZCulling)
		: streamlod::host::HiZSnapshot{};

	if (deferredPass) {
		lastActiveGrid_ = activeCells;
		lastHiZValid_ = hiZ.valid;
	}

	streamlod::adapter::CullDispatchInput cullInput{};
	cullInput.frustum = frustum;
	cullInput.activeCells = activeCells;
	cullInput.hiZ = hiZ;
	cullInput.maxRenderDistance = settings.MaxRenderDistance;
	cullInput.minRenderDistance = 0.0f;
	cullInput.projScale = projScale;
	cullInput.minPixelSize = deferredPass ? settings.MinPixelSize : std::max(2.0f, settings.MinPixelSize);
	cullInput.occlusionBias = settings.OcclusionBias;
	cullInput.enableFrustumCull = settings.EnableFrustumCulling;
	cullInput.enableActiveCellCull = settings.EnableActiveCellCulling;
	cullInput.reverseZ = reverseZ;

	bool culled = false;
	{
		if (deferredPass) globals::profiler->BeginPass("StreamLOD::Cull");
		culled = testCullPipeline_.DispatchCull(ctx, cullInput);
		if (deferredPass) globals::profiler->EndPass();
	}

	if (culled) {
		const streamlod::host::WeatherFogSnapshot fog = streamlod::host::ReadWeatherFogParams();
		RenderParamsCB rcb{};
		rcb.fogNearColor[0] = fog.nearColor[0];
		rcb.fogNearColor[1] = fog.nearColor[1];
		rcb.fogNearColor[2] = fog.nearColor[2];
		rcb.fogNearColor[3] = fog.valid ? 1.0f : 0.0f;
		rcb.fogFarColor[0] = fog.farColor[0];
		rcb.fogFarColor[1] = fog.farColor[1];
		rcb.fogFarColor[2] = fog.farColor[2];
		rcb.fogFarColor[3] = settings.DebugColorByCell ? 1.0f : 0.0f;
		for (int i = 0; i < 4; ++i) rcb.fogParam[i] = fog.fogParam[i];
		rcb.activeGridOriginX = activeCells.originCellX;
		rcb.activeGridOriginY = activeCells.originCellY;
		rcb.activeGridLength = activeCells.gridLength;
		rcb.flags = (reverseZ ? kRenderFlagReverseZ : 0u) | (deferredPass ? 0u : kRenderFlagInReflection);
		renderParamsCB_->Update(rcb);

		if (deferredPass) {
			streamlod::host::BindDeferredGBufferTargets(ctx);
			const float2 renderSize = Util::ConvertToDynamic({ static_cast<float>(screenW), static_cast<float>(screenH) });
			D3D11_VIEWPORT vp{ 0.0f, 0.0f, std::max(1.0f, renderSize.x), std::max(1.0f, renderSize.y), 0.0f, 1.0f };
			ctx->RSSetViewports(1, &vp);
		}

		const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		const bool manualReverseDS = reverseZ && !streamlod::host::HostAutoFlipsDepthStencilState();
		ctx->OMSetBlendState(blendStateOpaque_.get(), blendFactor, 0xFFFFFFFFu);
		ctx->OMSetDepthStencilState(manualReverseDS ? dsStateReverseZ_.get() : dsStateStandardZ_.get(), 0u);
		ctx->RSSetState(rsStateSolid_.get());

		ctx->IASetInputLayout(nullptr);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->IASetIndexBuffer(testMeshIndexBuf_.get(), DXGI_FORMAT_R16_UINT, 0u);

		ID3D11Buffer* renderCB[1]{ renderParamsCB_->CB() };
		ID3D11Buffer* perFrameCB[1]{ *globals::game::perFrame.get() };
		ID3D11Buffer* hostPSCBs[3]{
			globals::state->permutationCB->CB(),
			globals::state->sharedDataCB->CB(),
			globals::state->featureDataCB->CB()
		};
		ID3D11ShaderResourceView* vsSRVs[3]{
			testMeshVerticesBuf_->srv.get(),
			testCullPipeline_.GetInstancesSRV(),
			testCullPipeline_.GetVisibleIndicesSRV()
		};
		ID3D11SamplerState* psSamplers[1]{ linearSampler_.get() };

		ctx->VSSetShader(vs, nullptr, 0);
		ctx->VSSetConstantBuffers(0, 1, renderCB);
		ctx->VSSetConstantBuffers(12, 1, perFrameCB);
		ctx->VSSetShaderResources(0, 3, vsSRVs);

		ctx->PSSetShader(ps, nullptr, 0);
		ctx->PSSetConstantBuffers(0, 1, renderCB);
		ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
		ctx->PSSetConstantBuffers(12, 1, perFrameCB);
		ctx->PSSetSamplers(0, 1, psSamplers);

		{
			if (deferredPass) globals::profiler->BeginPass("StreamLOD::Draw");
			ctx->DrawIndexedInstancedIndirect(testCullPipeline_.GetIndirectArgsBuffer(), 0u);
			if (deferredPass) globals::profiler->EndPass();
		}

		ID3D11ShaderResourceView* nullVSSRVs[3]{ nullptr, nullptr, nullptr };
		ctx->VSSetShaderResources(0, 3, nullVSSRVs);
		if (deferredPass) {
			lastFrameRendered_ = globals::game::graphicsState ? globals::game::graphicsState->frameCount : 0u;
		}
	}

	if (deferredPass && globals::game::stateUpdateFlags) {
		globals::game::stateUpdateFlags->set(
			RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET,
			RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND,
			RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_RASTER_CULL_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC,
			RE::BSGraphics::ShaderFlags::DIRTY_PRIMITIVE_TOPO);
	}

	if (deferredPass && globals::state->frameAnnotations) {
		globals::state->EndPerfEvent();
	}
}
