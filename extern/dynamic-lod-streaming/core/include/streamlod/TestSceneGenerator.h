#pragma once

#include <cstdint>
#include <vector>

#include "streamlod/Types.h"

namespace streamlod
{
// Vertex format for Milestone 0 procedural test meshes.
// Matches InputLayout in `adapter/StreamLODFeature.cpp` and `StreamLODTest.hlsl`.
struct TestMeshVertex
{
    float pos[3];
    float normal[3];
    float uv[2];
    float color[4];
};
static_assert(sizeof(TestMeshVertex) == 48, "TestMeshVertex must be tightly packed (48 bytes)");

struct TestMeshGeometry
{
    std::vector<TestMeshVertex> vertices;
    std::vector<std::uint16_t> indices;
    float boundRadius = 0.0f;
    Aabb bounds{};
};

struct TestSceneConfig
{
    // Default anchor sits in Whiterun tundra just west of Whiterun / south of Western Watchtower.
    Vec3 anchorPos{ -12288.0f, -8192.0f, -3400.0f };
    std::uint32_t instanceCount = 10000u;
    float innerRadius = 2048.0f;    // Keep immediate spawn origin clean while still crossing 5x5 cell borders
    float outerRadius = 90000.0f;   // Covers ~22 cells across Whiterun tundra
    float minScale = 0.75f;
    float maxScale = 1.65f;
    float heightJitter = 120.0f;
    std::uint32_t seed = 0x57485452u; // 'WHTR'
    bool includeCellGridBeacons = true;
};

// Generates a lightweight, outward-normal 3D stylized pine-tree / obelisk mesh (~450 units tall)
// suitable for validating Reverse-Z/Standard-Z depth, lighting, Skylighting, fog, and motion vectors.
[[nodiscard]] TestMeshGeometry GenerateStylizedPineTestMesh();

// Deterministically generates `config.instanceCount` GPU instances across Whiterun tundra
// (or around any anchor position) for Milestone 0 GPU culling & instancing validation.
[[nodiscard]] std::vector<GpuInstanceData> GenerateTestSceneInstances(const TestSceneConfig& config = {});

} // namespace streamlod
