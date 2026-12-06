// ============================================================================
// StreamLOD Milestone 7 — Hybrid Distant Grass GPU Scatter & Cache Compaction
// ----------------------------------------------------------------------------
// Dual-mode compute pipeline producing compact 32-byte `GpuGrassBlade` records
// into a single unified `DrawInstancedIndirect` buffer (`VertexCount = 12`):
//   1. Default (Procedural Zero-Cache Scatter, [numthreads(8, 8, 1)], 32x32 groups):
//      - World-snapped 256x256 candidate grid around CameraPos.xy (ZERO swimming!)
//      - Deterministic world-grid hash jitter, yaw, scale, brightness & wind seed
//      - Skips any cell already resident in optional NGIO `.cgid` cache bitmask
//      - Rejects outside [MinDistance..MaxDistance], outside 6-plane frustum,
//        non-LAND (`TexVertexColor.a < 0.5`), underwater (`worldZ < water + 8`),
//        or inside CPU-rasterized building/bridge/wall exclusion (`TexBuildingMask > 0.25`)
//      - Samples `TexQuadPalettes` + `TexSplatWeights` (exact unshared 9x9 quadrant
//        layout from TerrainRvtBake.hlsl) -> dominant LTEX -> `GrassMaterialLut`:
//        rejects roads/cobbles/paths/ice/sheer-rock, picks weighted GRAS species,
//        enforces min/max slope (`TexWorldNormal.z >= cos(maxSlope)`) and density
//      - Computes smooth near/far/active-cell fade + groupshared atomic compaction
//   2. `CULL_CACHED_BLADES` (Optional NGIO `.cgid` Ring-Buffer Compaction, [numthreads(64, 1, 1)]):
//      - Per-blade frustum, distance, and smooth near/far/active-cell fade compaction
//        appending directly into the exact same output buffer & IndirectArgs counter!
// ============================================================================

#include "StreamLOD/Common.hlsli"

// Byte-for-byte match with `streamlod::adapter::GpuGrassBlade` (32 bytes).
struct GpuGrassBlade
{
	float4 posAndYaw;       // xyz = absolute world pos, w = yawRad
	float scale;            // clump scale multiplier
	uint packedNormalFade;  // byte0=nx, byte1=ny, byte2=brightness(128=1.0), byte3=fade(255=1.0)
	uint speciesAndFlags;   // low16=speciesIndex, high16=flags (bit0=fitToSlope, bit1=fromCache)
	uint packedSeedTint;    // rgb8=VCLR/variation tint, a8=wind phase seed
};

// Byte-for-byte match with `streamlod::adapter::GpuGrassSpeciesMeta` (32 bytes).
struct GpuGrassSpeciesMeta
{
	float meshWidth;
	float meshHeight;
	float minSlopeCos;
	float maxSlopeCos;

	float densityWeight;
	uint atlasSlice;
	uint flags;           // bit0=fitToSlope, bit1=uniformScaling, bit2=underwater, bit3=resident
	uint packedMedianRgb; // rgb8=median vertex color, a8=alphaCutoff*255
};

// Byte-for-byte match with `streamlod::adapter::GpuGrassMaterialLutEntry` (32 bytes).
struct GpuGrassMaterialLutEntry
{
	uint packedSpecies01; // low16=species[0], high16=species[1]
	uint packedSpecies23; // low16=species[2], high16=species[3]
	uint flags;           // bit0=isRoadOrExclusion, bit1=hasValidSpecies
	uint reserved;

	float4 speciesCdf;    // normalized cumulative selection weights
};

// Byte-for-byte match with `streamlod::adapter::GrassGenParamsCB` (288 bytes).
cbuffer GrassGenParams : register(b0)
{
	float4 FrustumPlanes[6];

	float4 CameraPosAndSpacing; // xyz = cameraPos, w = world-snapped grid cell spacing
	int2 GridBaseCoord;
	uint GridDim;
	uint MaxOutputBlades;

	float2 AtlasWorldMin;
	float2 AtlasInvWorldSize;

	float2 AtlasTexSize;
	float2 AtlasInvTexSize;

	uint QuadsX;
	uint QuadsY;
	float2 SplatInvTexSize;

	float MinHeight;
	float HeightRange;
	float DefaultWaterHeight;
	float DensityScale;

	float MinDistance;
	float MaxDistance;
	float FadeWidth;
	float BladeHeightScale;

	int2 ActiveGridOrigin;
	uint ActiveGridLength;
	uint GenFlags;

	uint ActiveMaskLo;
	uint ActiveMaskHi;
	uint SpeciesCount;
	uint TerrainLayerCount;

	int2 CachedGridOrigin;
	uint CachedSlotStride;
	uint ActiveCachedSlotCount;

	uint4 CachedCellMask[2]; // 16x16 = 256-bit mask of resident .cgid cells
};

// Byte-for-byte match with `StreamLOD::CellFadeCB` (256 bytes).
cbuffer CellFadeParams : register(b1)
{
	float4 CellFade[16];
};

static const uint kSpeciesFlagFitToSlope = 1u << 0;
static const uint kSpeciesFlagUnderwater = 1u << 2;

static const uint kLutFlagRoadOrExclusion = 1u << 0;
static const uint kLutFlagHasValidSpecies = 1u << 1;

static const uint kBladeFlagFitToSlope = 1u << 0;
static const uint kBladeFlagFromCache = 1u << 1;

static const uint kGenFlagFrustumCull = 1u << 0;
static const uint kGenFlagActiveCellCull = 1u << 1;
static const uint kGenFlagHasBuildingMask = 1u << 2;
static const uint kGenFlagHasCachedCells = 1u << 3;
static const uint kGenFlagHasCellFadeCB = 1u << 4;

static const float kGrassBoundRadius = 96.0f;

RWStructuredBuffer<GpuGrassBlade> OutBlades : register(u0);
// Raw UAV windowed onto DrawInstancedIndirect::InstanceCount (byte offset 4 of IndirectArgs).
RWByteAddressBuffer IndirectInstanceCount : register(u1);

bool PassesFrustumSphere(float3 worldPos, float radius)
{
	if ((GenFlags & kGenFlagFrustumCull) == 0u) {
		return true;
	}
	[unroll]
	for (uint p = 0u; p < 6u; ++p) {
		if (dot(FrustumPlanes[p].xyz, worldPos) - FrustumPlanes[p].w < -radius) {
			return false;
		}
	}
	return true;
}

float EvaluateActiveCellVisibility(int2 cellCoord)
{
	if ((GenFlags & kGenFlagActiveCellCull) == 0u || ActiveGridLength == 0u) {
		return 1.0f;
	}
	if (StreamLODIsCellAttached(cellCoord, ActiveGridOrigin, ActiveGridLength, uint2(ActiveMaskLo, ActiveMaskHi))) {
		return 0.0f;
	}
	if ((GenFlags & kGenFlagHasCellFadeCB) != 0u) {
		return StreamLODLookupCellFade(cellCoord, ActiveGridOrigin, ActiveGridLength, CellFade);
	}
	return 1.0f;
}

float ComputeDistanceFade(float distXY)
{
	const float nearFade = saturate((distXY - MinDistance) / max(FadeWidth, 1.0f));
	const float farBand = max(FadeWidth * 1.5f, 1024.0f);
	const float farStart = max(MinDistance + FadeWidth, MaxDistance - farBand);
	const float farFade = 1.0f - smoothstep(farStart, MaxDistance, distXY);
	return nearFade * farFade;
}

uint PackUnorm8(float v)
{
	return (uint)round(saturate(v) * 255.0f);
}

groupshared uint sGroupCount;
groupshared uint sGroupBase;

#if defined(CULL_CACHED_BLADES)

StructuredBuffer<GpuGrassBlade> CachedBlades : register(t8);
StructuredBuffer<uint4> ActiveCachedSlots : register(t9); // x=ringSlot, y=bladeCount, z=asuint(cellX), w=asuint(cellY)

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gtid : SV_GroupIndex)
{
	if (gtid == 0u) {
		sGroupCount = 0u;
		sGroupBase = 0u;
	}
	GroupMemoryBarrierWithGroupSync();

	bool survive = false;
	GpuGrassBlade outBlade = (GpuGrassBlade)0;

	if (gid.y < ActiveCachedSlotCount) {
		const uint4 slotInfo = ActiveCachedSlots[gid.y];
		const uint localBladeIdx = tid.x;
		if (localBladeIdx < slotInfo.y) {
			const uint ringIdx = slotInfo.x * CachedSlotStride + localBladeIdx;
			outBlade = CachedBlades[ringIdx];

			const float2 dxy = outBlade.posAndYaw.xy - CameraPosAndSpacing.xy;
			const float distXY = length(dxy);

			if (distXY >= MinDistance && distXY <= MaxDistance) {
				const int2 cellCoord = int2(asint(slotInfo.z), asint(slotInfo.w));
				const float cellFade = EvaluateActiveCellVisibility(cellCoord);
				const float fade = ComputeDistanceFade(distXY) * cellFade;

				if (fade > 0.01f && PassesFrustumSphere(outBlade.posAndYaw.xyz, kGrassBoundRadius)) {
					// Stamp live per-frame smooth near/far/active-cell fade into byte 3 of packedNormalFade.
					outBlade.packedNormalFade = (outBlade.packedNormalFade & 0x00FFFFFFu) | (PackUnorm8(fade) << 24u);
					survive = true;
				}
			}
		}
	}

	uint localSlot = 0u;
	if (survive) {
		InterlockedAdd(sGroupCount, 1u, localSlot);
	}
	GroupMemoryBarrierWithGroupSync();

	if (gtid == 0u && sGroupCount > 0u) {
		uint groupBase = 0u;
		IndirectInstanceCount.InterlockedAdd(0u, sGroupCount, groupBase);
		sGroupBase = groupBase;
	}
	GroupMemoryBarrierWithGroupSync();

	if (survive) {
		const uint dstIdx = sGroupBase + localSlot;
		if (dstIdx < MaxOutputBlades) {
			OutBlades[dstIdx] = outBlade;
		}
	}
}

#else // Procedural Zero-Cache World-Snapped Scatter

SamplerState LinearClampSampler : register(s0);
Texture2D<unorm float> TexHeightmap : register(t0);
Texture2D<float2> TexWorldNormal : register(t1);
Texture2D<float4> TexVertexColor : register(t2);
Texture2D<uint4> TexQuadPalettes : register(t3);
Texture2D<float4> TexSplatWeights : register(t4);
Texture2D<unorm float> TexBuildingMask : register(t5);
StructuredBuffer<GpuGrassMaterialLutEntry> GrassMaterialLut : register(t6);
StructuredBuffer<GpuGrassSpeciesMeta> GrassSpeciesMeta : register(t7);

uint HashUint(uint v)
{
	v ^= v >> 16u;
	v *= 0x7FEB352Du;
	v ^= v >> 15u;
	v *= 0x846CA68Bu;
	v ^= v >> 16u;
	return v;
}

uint4 HashGridCoord(int2 g)
{
	const uint ux = asuint(g.x);
	const uint uy = asuint(g.y);
	const uint h0 = HashUint(ux * 1664525u ^ (uy * 1013904223u + 0x9E3779B9u));
	const uint h1 = HashUint(h0 ^ (uy * 2246822519u + 0x85EBCA6Bu));
	const uint h2 = HashUint(h1 ^ (ux * 3266489917u + 0xC2B2AE35u));
	const uint h3 = HashUint(h2 ^ (h0 + 0x27D4EB2Fu));
	return uint4(h0, h1, h2, h3);
}

bool IsCellCoveredByCachedCgid(int2 cellCoord)
{
	if ((GenFlags & kGenFlagHasCachedCells) == 0u) {
		return false;
	}
	const int2 rel = cellCoord - CachedGridOrigin;
	if (rel.x < 0 || rel.x >= 16 || rel.y < 0 || rel.y >= 16) {
		return false;
	}
	const uint bit = (uint)(rel.y * 16 + rel.x);
	const uint wordIdx = bit >> 5u;
	const uint vecIdx = wordIdx >> 2u;
	const uint comp = wordIdx & 3u;
	const uint4 v = (vecIdx == 0u) ? CachedCellMask[0] : CachedCellMask[1];
	const uint word = (comp == 0u) ? v.x : ((comp == 1u) ? v.y : ((comp == 2u) ? v.z : v.w));
	return (word & (1u << (bit & 31u))) != 0u;
}

uint ExtractPaletteSlot(uint4 palette, uint slot)
{
	return (slot == 0u) ? palette.x : ((slot == 1u) ? palette.y : ((slot == 2u) ? palette.z : palette.w));
}

float ExtractWeightSlot(float4 w, uint slot)
{
	return (slot == 0u) ? w.x : ((slot == 1u) ? w.y : ((slot == 2u) ? w.z : w.w));
}

uint ExtractLutSpecies(GpuGrassMaterialLutEntry entry, uint pick)
{
	if (pick == 0u) return entry.packedSpecies01 & 0xFFFFu;
	if (pick == 1u) return (entry.packedSpecies01 >> 16u) & 0xFFFFu;
	if (pick == 2u) return entry.packedSpecies23 & 0xFFFFu;
	return (entry.packedSpecies23 >> 16u) & 0xFFFFu;
}

[numthreads(8, 8, 1)]
void main(uint3 tid : SV_DispatchThreadID, uint gtid : SV_GroupIndex)
{
	if (gtid == 0u) {
		sGroupCount = 0u;
		sGroupBase = 0u;
	}
	GroupMemoryBarrierWithGroupSync();

	bool survive = false;
	GpuGrassBlade outBlade = (GpuGrassBlade)0;

	if (tid.x < GridDim && tid.y < GridDim && SpeciesCount > 0u && TerrainLayerCount > 0u) {
		// World-snapped integer candidate coordinate -> 100% camera-independent deterministic scatter!
		const int2 worldGrid = GridBaseCoord + int2(tid.xy);
		const uint4 h = HashGridCoord(worldGrid);

		const float jx = 0.12f + 0.76f * ((float)(h.x & 0xFFFFu) * (1.0f / 65535.0f));
		const float jy = 0.12f + 0.76f * ((float)(h.x >> 16u) * (1.0f / 65535.0f));
		const float2 worldXY = (float2(worldGrid) + float2(jx, jy)) * CameraPosAndSpacing.w;

		const float2 dxy = worldXY - CameraPosAndSpacing.xy;
		const float distXY = length(dxy);

		if (distXY >= MinDistance && distXY <= MaxDistance) {
			const int2 cellCoord = StreamLODWorldToCell(worldXY);
			const float cellFade = EvaluateActiveCellVisibility(cellCoord);
			const float fade = ComputeDistanceFade(distXY) * cellFade;

			const float2 atlasNorm = (worldXY - AtlasWorldMin) * AtlasInvWorldSize;
			const bool inAtlas = all(atlasNorm >= 0.0f) && all(atlasNorm <= 1.0f);

			if (fade > 0.01f && inAtlas && !IsCellCoveredByCachedCgid(cellCoord)) {
				// Reject inside CPU-rasterized static building/bridge/wall exclusion footprint mask.
				float bldgMask = 0.0f;
				if ((GenFlags & kGenFlagHasBuildingMask) != 0u) {
					bldgMask = TexBuildingMask.SampleLevel(LinearClampSampler, atlasNorm, 0.0f);
				}

				if (bldgMask <= 0.25f) {
					const float2 atlasUV = (atlasNorm * (AtlasTexSize - 1.0f) + 0.5f) * AtlasInvTexSize;
					const float4 vclr = TexVertexColor.SampleLevel(LinearClampSampler, atlasUV, 0.0f);

					// Require genuine LAND cell data (vclr.a >= 0.5).
					if (vclr.a >= 0.5f) {
						const float hNorm = TexHeightmap.SampleLevel(LinearClampSampler, atlasUV, 0.0f);
						const float worldZ = MinHeight + hNorm * HeightRange;
						const float3 worldPos = float3(worldXY.x, worldXY.y, worldZ);

						if (PassesFrustumSphere(worldPos, kGrassBoundRadius)) {
							// Exact unshared 9x9 quadrant splat layout matching TerrainRvtBake.hlsl.
							const float2 quadFloat = atlasNorm * float2((float)QuadsX, (float)QuadsY);
							const int2 quadCoord = clamp(
								int2(floor(quadFloat)),
								int2(0, 0),
								int2((int)QuadsX - 1, (int)QuadsY - 1));
							const float2 quadFrac = saturate(quadFloat - float2(quadCoord));
							const float2 splatUV = (float2(quadCoord) * 9.0f + 0.5f + quadFrac * 8.0f) * SplatInvTexSize;

							const uint4 palette = TexQuadPalettes.Load(int3(quadCoord, 0));
							const float4 splatW = TexSplatWeights.SampleLevel(LinearClampSampler, splatUV, 0.0f);

							// Reject roads/cobbles/dirtpaths/ice/sheer-rock even on feathered edges,
							// and select the dominant valid terrain LTEX material.
							float roadWeight = 0.0f;
							float bestWeight = -1.0f;
							uint domMatIdx = 0xFFFFu;

							[unroll]
							for (uint k = 0u; k < 4u; ++k) {
								const uint matIdx = ExtractPaletteSlot(palette, k);
								const float w = ExtractWeightSlot(splatW, k);
								if (matIdx < TerrainLayerCount && w > 0.001f) {
									const GpuGrassMaterialLutEntry cand = GrassMaterialLut[matIdx];
									if ((cand.flags & kLutFlagRoadOrExclusion) != 0u) {
										roadWeight += w;
									}
									if (w > bestWeight) {
										bestWeight = w;
										domMatIdx = matIdx;
									}
								}
							}

							if (roadWeight <= 0.25f && domMatIdx < TerrainLayerCount) {
								const GpuGrassMaterialLutEntry domEntry = GrassMaterialLut[domMatIdx];
								if ((domEntry.flags & kLutFlagRoadOrExclusion) == 0u &&
									(domEntry.flags & kLutFlagHasValidSpecies) != 0u) {
									const float uPick = (float)(h.y & 0xFFFFu) * (1.0f / 65535.0f);
									uint pickSlot = 0u;
									if (uPick > domEntry.speciesCdf.x) pickSlot = 1u;
									if (uPick > domEntry.speciesCdf.y) pickSlot = 2u;
									if (uPick > domEntry.speciesCdf.z) pickSlot = 3u;

									const uint speciesIdx = ExtractLutSpecies(domEntry, pickSlot);
									if (speciesIdx < SpeciesCount) {
										const GpuGrassSpeciesMeta sp = GrassSpeciesMeta[speciesIdx];
										const bool allowUnderwater = (sp.flags & kSpeciesFlagUnderwater) != 0u;

										if (allowUnderwater || worldZ >= DefaultWaterHeight + 8.0f) {
											const float2 nRG = TexWorldNormal.SampleLevel(LinearClampSampler, atlasUV, 0.0f);
											const float2 nxy = nRG * 2.0f - 1.0f;
											const float nz = sqrt(saturate(1.0f - dot(nxy, nxy)));

											if (nz >= sp.maxSlopeCos && nz <= sp.minSlopeCos + 1e-4f) {
												const float uDensity = (float)(h.y >> 16u) * (1.0f / 65535.0f);
												const float survivalProb = saturate(sp.densityWeight * DensityScale);

												if (uDensity <= survivalProb) {
													const float yawRad = (float)(h.z & 0xFFFFu) * (6.2831853f / 65535.0f);
													const float scale = lerp(0.80f, 1.26f, (float)(h.z >> 16u) * (1.0f / 65535.0f));
													const float brightness = lerp(0.84f, 1.12f, (float)(h.w & 0xFFFFu) * (1.0f / 65535.0f));
													const uint windSeed = (h.w >> 24u) & 0xFFu;

													const uint nxU8 = PackUnorm8(nRG.x);
													const uint nyU8 = PackUnorm8(nRG.y);
													const uint brU8 = PackUnorm8(brightness * 0.5f);
													const uint fdU8 = PackUnorm8(fade);

													// Subtle per-blade organic tint blended with terrain VCLR.
													const float3 bladeTint = saturate(lerp(float3(1.0f, 1.0f, 1.0f), vclr.rgb, 0.35f));
													const uint packedTint =
														PackUnorm8(bladeTint.r) |
														(PackUnorm8(bladeTint.g) << 8u) |
														(PackUnorm8(bladeTint.b) << 16u) |
														(windSeed << 24u);

													const uint bladeFlags = ((sp.flags & kSpeciesFlagFitToSlope) != 0u) ? kBladeFlagFitToSlope : 0u;

													outBlade.posAndYaw = float4(worldPos, yawRad);
													outBlade.scale = scale;
													outBlade.packedNormalFade = nxU8 | (nyU8 << 8u) | (brU8 << 16u) | (fdU8 << 24u);
													outBlade.speciesAndFlags = (speciesIdx & 0xFFFFu) | (bladeFlags << 16u);
													outBlade.packedSeedTint = packedTint;
													survive = true;
												}
											}
										}
									}
								}
							}
						}
					}
				}
			}
		}
	}

	uint localSlot = 0u;
	if (survive) {
		InterlockedAdd(sGroupCount, 1u, localSlot);
	}
	GroupMemoryBarrierWithGroupSync();

	if (gtid == 0u && sGroupCount > 0u) {
		uint groupBase = 0u;
		IndirectInstanceCount.InterlockedAdd(0u, sGroupCount, groupBase);
		sGroupBase = groupBase;
	}
	GroupMemoryBarrierWithGroupSync();

	if (survive) {
		const uint dstIdx = sGroupBase + localSlot;
		if (dstIdx < MaxOutputBlades) {
			OutBlades[dstIdx] = outBlade;
		}
	}
}

#endif // CULL_CACHED_BLADES
