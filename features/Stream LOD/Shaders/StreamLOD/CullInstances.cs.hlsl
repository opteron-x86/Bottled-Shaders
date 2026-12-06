#include "Common/FrameBuffer.hlsli"
#include "StreamLOD/Common.hlsli"

// Byte-for-byte match with `streamlod::adapter::GpuCullParamsCB`.
cbuffer CullParams : register(b0)
{
	float4 FrustumPlanes[6];

	float MaxDistSq;
	float MinDistSq;
	float ProjScale;
	float MinPixelSize;

	float HiZEnabled;
	float HiZWidth;
	float HiZHeight;
	float HiZTexelPixels;

	float HiZMipCount;
	float OcclusionBias;
	float2 HiZUVScale;

	int2 ActiveGridOrigin;
	uint ActiveGridLength;
	uint ActiveGridEnabled;

	uint2 ActiveMaskLoHi;
	uint InstanceCount;
	uint CullFlags; // bit 0=frustum, bit 1=reverseZ, bit 2=checkModelMeta, bit 3=checkVisibilityBits, bit 4=mesh3DEnabled, bit 5=impostorsEnabled

	float Mesh3DMaxDist;    // Outer edge of Tier-0 3D tree ring (fadeEnd)
	float Mesh3DFadeStart;  // Inner edge of 3D -> impostor cross-fade
	uint Mesh3DBucketCount; // Active 3D bucket count
	uint Mesh3DReserved;
};

StructuredBuffer<GpuInstanceData> Instances : register(t0);
Texture2D<float> HiZ : register(t1);
StructuredBuffer<GpuImpostorModelMeta> ModelMeta : register(t2);
StructuredBuffer<uint> EnableVisibilityBits : register(t3);
StructuredBuffer<GpuTree3DModelBucket> Tree3DBuckets : register(t4);

RWStructuredBuffer<uint> VisibleIndices : register(u0);
// Raw UAV windowed onto DrawIndexedInstancedIndirect::InstanceCount (byte offset 4 of args buffer).
RWByteAddressBuffer VisibleCounter : register(u1);
RWStructuredBuffer<uint> Mesh3DVisibleIndices : register(u2);
RWByteAddressBuffer Mesh3DModelCounts : register(u3);

static const uint kCullFlagFrustum = 1u << 0;
static const uint kCullFlagReverseZ = 1u << 1;
static const uint kCullFlagCheckModelMeta = 1u << 2;
static const uint kCullFlagCheckVisibilityBits = 1u << 3;
static const uint kCullFlagMesh3DEnabled = 1u << 4;
static const uint kCullFlagImpostorsEnabled = 1u << 5;

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
	const uint idx = tid.x;
	if (idx >= InstanceCount)
		return;

	const GpuInstanceData inst = Instances[idx];
	const uint instFlags = asuint(inst.rotRadiusIdxFlg.w);
	if ((instFlags & STREAMLOD_INST_ACTIVE) == 0u)
		return;

	// 0a. Runtime EnableParent / quest-state visibility bitset check (M1a/M1b).
	if ((CullFlags & kCullFlagCheckVisibilityBits) != 0u) {
		if (!StreamLODIsBitSet(EnableVisibilityBits, idx)) {
			return;
		}
	}

	const float3 absWorldPos = inst.posAndScale.xyz;
	const float scale = max(inst.posAndScale.w, 0.01f);
	const float rotZ = inst.rotRadiusIdxFlg.x;
	const uint modelIndex = asuint(inst.rotRadiusIdxFlg.z);

	const bool checkMeta = (CullFlags & kCullFlagCheckModelMeta) != 0u;
	const bool impostorsEnabled = (CullFlags & kCullFlagImpostorsEnabled) != 0u;
	const bool mesh3DEnabled = (CullFlags & kCullFlagMesh3DEnabled) != 0u && Mesh3DMaxDist > 0.0f && Mesh3DBucketCount > 0u;

	// 0b. Model residency & baked framing sphere lookup (M1a impostor + M1b 3D mesh buckets).
	float3 sphereCenterWorld = absWorldPos + float3(0.0f, 0.0f, max(inst.rotRadiusIdxFlg.y * scale, 1.0f) * 0.5f);
	float boundRadius = max(inst.rotRadiusIdxFlg.y * scale, 1.0f);

	bool impReady = false;
	bool mesh3DReady = false;
	GpuTree3DModelBucket bucket = (GpuTree3DModelBucket)0;
	bucket.bucketIndex = STREAMLOD_INVALID_BUCKET;

	if (checkMeta) {
		if (impostorsEnabled) {
			const GpuImpostorModelMeta meta = ModelMeta[modelIndex];
			impReady = (meta.flags & STREAMLOD_META_READY) != 0u;
			if (impReady) {
				sphereCenterWorld = absWorldPos + StreamLODRotateZ(meta.boundCenterAndRadius.xyz * scale, rotZ);
				boundRadius = max(meta.boundCenterAndRadius.w * scale, 1.0f);
			}
		}
		if (mesh3DEnabled) {
			bucket = Tree3DBuckets[modelIndex];
			mesh3DReady = (bucket.bucketIndex != STREAMLOD_INVALID_BUCKET) && (bucket.bucketIndex < Mesh3DBucketCount);
			if (mesh3DReady && !impReady) {
				sphereCenterWorld = absWorldPos + StreamLODRotateZ(bucket.boundCenterAndRadius.xyz * scale, rotZ);
				boundRadius = max(bucket.boundCenterAndRadius.w * scale, 1.0f);
			}
		}
		if (!impReady && !mesh3DReady) {
			return;
		}
	}

	// 1. Live active 5x5 (or uGridsToLoad^2) loaded-cell handoff culling.
	if (ActiveGridEnabled != 0u && ActiveGridLength > 0u) {
		const int2 cellCoord = StreamLODWorldToCell(absWorldPos.xy);
		if (StreamLODIsCellAttached(cellCoord, ActiveGridOrigin, ActiveGridLength, ActiveMaskLoHi)) {
			return;
		}
	}

	// 2. Camera-relative vector & distance culling (stereo midpoint + IPD padding under VR).
	const float3 dv = sphereCenterWorld - StreamLODStereoMidpointPos();
	const float distSq = dot(dv, dv);
	if (distSq > MaxDistSq || distSq < MinDistSq)
		return;

#if defined(FRAMEBUFFER_STEREOSCOPIC)
	const float frustumRadius = boundRadius + 32.0f;
#else
	const float frustumRadius = boundRadius;
#endif

	// 3. World-space 6-plane frustum sphere culling.
	if ((CullFlags & kCullFlagFrustum) != 0u) {
		[unroll]
		for (uint p = 0u; p < 6u; ++p) {
			if (dot(FrustumPlanes[p].xyz, sphereCenterWorld) - FrustumPlanes[p].w < -frustumRadius) {
				return;
			}
		}
	}

	// 4. Screen-space projected pixel size culling.
	const float dist = max(sqrt(distSq), 1.0f);
	const float projPx = (boundRadius / dist) * ProjScale;
	if (MinPixelSize > 0.0f && projPx < MinPixelSize)
		return;

	// 5. Conservative Hi-Z depth pyramid occlusion culling (disabled under VR stereo to avoid single-eye pop-in).
#if !defined(FRAMEBUFFER_STEREOSCOPIC)
	if (HiZEnabled > 0.5f && HiZWidth > 0.0f && HiZHeight > 0.0f) {
		const float4 clipCenter = mul(StreamLODCameraViewProj(0u), float4(dv, 1.0f));
		if (clipCenter.w > 0.0f) {
			const float2 uv = (clipCenter.xy / clipCenter.w) * float2(0.5f, -0.5f) + 0.5f;
			const float2 hiZSize = float2(HiZWidth, HiZHeight);
			const float2 tc = uv * hiZSize * HiZUVScale;
			const float rTexels = projPx / max(HiZTexelPixels, 1.0f);

			const float wantLevel = ceil(log2(max(2.0f * rTexels, 1.0f)));
			[branch]
			if (wantLevel <= (HiZMipCount - 1.0f)) {
				const int level = (int)wantLevel;
				const float mipScale = exp2((float)level);
				const float2 tcL = tc / mipScale;
				const float rTL = rTexels / mipScale;
				const int2 dimL = max(int2(ceil(hiZSize / mipScale)), int2(1, 1));

				const int2 t0 = int2(floor(tcL - rTL));
				const int2 t1 = int2(floor(tcL + rTL));

				const float nearScale = max(dist - boundRadius, 0.0f) / dist;
				const float3 dvNear = dv * nearScale;
				const float4 clipNear = mul(StreamLODCameraViewProj(0u), float4(dvNear, 1.0f));
				const float nearZ = clipNear.z / max(clipNear.w, 1e-4f);

				const bool reverseZ = (CullFlags & kCullFlagReverseZ) != 0u;
				float tileRefDepth = reverseZ ? 1.0f : 0.0f;

				[unroll]
				for (int y = 0; y < 3; ++y) {
					[unroll]
					for (int x = 0; x < 3; ++x) {
						if (t0.x + x <= t1.x && t0.y + y <= t1.y) {
							const int2 coord = clamp(t0 + int2(x, y), int2(0, 0), dimL - 1);
							const float sampleDepth = HiZ.Load(int3(coord, level));
							tileRefDepth = reverseZ
								? min(tileRefDepth, sampleDepth)
								: max(tileRefDepth, sampleDepth);
						}
					}
				}

				const bool occluded = reverseZ
					? (nearZ < tileRefDepth - OcclusionBias)
					: (nearZ > tileRefDepth + OcclusionBias);
				if (occluded) {
					return;
				}
			}
		}
	}
#endif

	// 6. Dual-tier LOD routing:
	//   - Near ring (dist <= Mesh3DMaxDist) with resident 3D model -> Tier-0 3D mesh bucket.
	//   - Cross-fade band [Mesh3DFadeStart, Mesh3DMaxDist] -> BOTH tiers with complementary screen-door dither.
	//   - Far ring (dist > Mesh3DMaxDist) or non-resident 3D model -> Tier-1 octahedral impostor (1 draw call).
	bool emit3D = false;
	bool emitImpostor = false;

	if (!checkMeta) {
		emitImpostor = true;
	} else if (mesh3DReady) {
		if (dist <= Mesh3DMaxDist) {
			emit3D = true;
		}
		if (impReady && dist >= Mesh3DFadeStart) {
			emitImpostor = true;
		}
	} else if (impReady) {
		emitImpostor = true;
	}

	if (emit3D) {
		uint localSlot = 0u;
		Mesh3DModelCounts.InterlockedAdd(bucket.bucketIndex * 4u, 1u, localSlot);
		if (localSlot < bucket.instanceCapacity) {
			Mesh3DVisibleIndices[bucket.instanceOffset + localSlot] = idx;
		} else if (impReady) {
			// Overflow safety: fall back to impostor instead of dropping trees.
			emitImpostor = true;
		}
	}

	if (emitImpostor) {
		uint outSlot = 0u;
		VisibleCounter.InterlockedAdd(0u, 1u, outSlot);
		VisibleIndices[outSlot] = idx;
	}
}
