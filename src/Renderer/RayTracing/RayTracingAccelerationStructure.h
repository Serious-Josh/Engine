#pragma once

#include "Renderer/RayTracing/ChunkedTable.h"
#include "Math/Matrix4.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

class BLASMemoryPool;
class Mesh;

enum class RayTracingAccelerationStructureBuildPreference
{
    FastTrace,
    FastBuild
};

struct RayTracingGeometryCounts
{
    std::size_t vertexCount = 0;
    std::size_t indexCount = 0;
};

struct RayTracingGeometryDescription
{
    const Mesh* mesh = nullptr;
    bool opaque = true;
    // Optional provisional counts; never publishes Mesh state. Indexed triangles only.
    std::optional<RayTracingGeometryCounts> countOverride;
};

struct RayTracingBottomLevelDescription
{
    std::vector<RayTracingGeometryDescription> geometries;

    RayTracingAccelerationStructureBuildPreference buildPreference =
        RayTracingAccelerationStructureBuildPreference::FastTrace;

    // Where the result is placed: a range of this pool, or a committed buffer of its own when null.
    BLASMemoryPool* memoryPool = nullptr;

    // Threads phase 8: built with ALLOW_COMPACTION, for a static BLAS that is later replaced by its compacted copy.
    bool allowCompaction = false;

    // RT perf round 9 (small-prop culling, ENGINE_RTPERF_SMALL_PROP_RADIUS): the geometry's object-space bounding radius
    // (half the bounds' diagonal); 0 when unknown, which never counts as small.
    float boundingRadius = 0.0f;
};

// ECS phase 9 (9b-3): the bottom-level index of a slot with nothing to draw: the TLAS's placeholder BLAS (one degenerate,
// finite triangle) with mask 0, never a NULL instance (DXR: an inactive instance may not become active in an update).
inline constexpr std::size_t PlaceholderBottomLevel = SIZE_MAX;

struct RayTracingInstanceDescription
{
    Matrix4 transform;

    std::uint32_t instanceID = 0;

    std::uint8_t mask = 0xFF;

    std::size_t bottomLevelIndex = 0;

    bool IsPlaceholder() const noexcept
    {
        return bottomLevelIndex == PlaceholderBottomLevel;
    }
};

struct RayTracingTopLevelDescription
{
    // ECS phase 9 (9e-0): copy-on-write chunks (a candidate shares the unchanged ones).
    ChunkedTable<RayTracingInstanceDescription> instances;

    RayTracingAccelerationStructureBuildPreference buildPreference =
        RayTracingAccelerationStructureBuildPreference::FastTrace;
};
