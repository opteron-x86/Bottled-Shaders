// ============================================================================
// StreamLOD Milestone 1b — Finalize Per-Submesh 3D Indirect Draw Arguments
// ----------------------------------------------------------------------------
// Copies clamped per-model visible instance counts (from CullInstances.cs.hlsl)
// into every resident 3D tree submesh's 20-byte DrawIndexedInstancedIndirect
// args struct on the GPU (zero CPU readbacks, < 0.005 ms).
// ============================================================================

struct SubmeshArgDesc
{
	uint bucketIndex;
	uint indexCount;
	uint instanceCapacity;
	uint startIndexLocation;
};

cbuffer FinalizeParams : register(b0)
{
	uint SubmeshCount;
	uint3 Pad;
};

StructuredBuffer<SubmeshArgDesc> SubmeshDescs : register(t0);
ByteAddressBuffer Mesh3DModelCounts : register(t1);
RWByteAddressBuffer IndirectArgs : register(u0);

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
	const uint s = tid.x;
	if (s >= SubmeshCount) {
		return;
	}

	const SubmeshArgDesc desc = SubmeshDescs[s];
	const uint rawCount = Mesh3DModelCounts.Load(desc.bucketIndex * 4u);
	const uint clampedCount = min(rawCount, desc.instanceCapacity);

	const uint baseByte = s * 20u;
	IndirectArgs.Store(baseByte + 0u, desc.indexCount);
	IndirectArgs.Store(baseByte + 4u, clampedCount);
	IndirectArgs.Store(baseByte + 8u, desc.startIndexLocation);
	IndirectArgs.Store(baseByte + 12u, 0u);
	IndirectArgs.Store(baseByte + 16u, 0u);
}
