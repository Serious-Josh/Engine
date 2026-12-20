#pragma once

#include "Renderer/RayTracing/ChunkedTable.h"
#include "Math/Matrix4.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

class BLASMemoryPool;
class BottomLevelAccelerationStructure;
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

// M5: one (subdivision level, format) bucket of an opacity micromap array or of a BLAS geometry's OMM references
// (NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_USAGE_COUNT; format 1 = OC1 2-state, 2 = OC1 4-state).
struct RayTracingOpacityMicromapUsage
{
    std::uint32_t count = 0;
    std::uint32_t subdivisionLevel = 0;
    std::uint32_t format = 0;
};

// M5: the opacity micromaps a triangle geometry links (NVAPI OMM_TRIANGLES): a built OMM array, and one signed index per
// triangle (R32: >= 0 an OMM of the array, -1 fully transparent, -2 fully opaque, -3/-4 fully unknown). The caller keeps
// both buffers alive and unchanged for the BLAS's lifetime.
struct RayTracingOpacityMicromapAttachment
{
    std::uint64_t arrayAddress = 0;
    std::uint64_t indexBufferAddress = 0;
    std::vector<RayTracingOpacityMicromapUsage> usage;
};

struct RayTracingGeometryDescription
{
    const Mesh* mesh = nullptr;
    bool opaque = true;
    // Optional provisional counts; never publishes Mesh state. Indexed triangles only.
    std::optional<RayTracingGeometryCounts> countOverride;
    // M5: the geometry's opacity micromaps (built through NVAPI; the geometry must be non-opaque). Null: plain triangles.
    const RayTracingOpacityMicromapAttachment* opacityMicromaps = nullptr;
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

    // Foliage wind: built with ALLOW_UPDATE for geometry the GPU moves every frame (wind poses), refit in place by
    // BottomLevelAccelerationStructure::Refit and never compacted. Not with Mega Geometry clusters; with opacity micromaps
    // (NVAPI), the refits keep the same micromap linkage.
    bool allowUpdate = false;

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

    // D3D12_RAYTRACING_INSTANCE_FLAGS. Masked materials: FORCE_NON_OPAQUE on instances whose slot materials include a masked
    // one (RayTracingSceneResources::Update), so their candidates run the alpha test; NONE otherwise.
    std::uint8_t flags = 0;

    // F4 Cutout shadows (decision N4): every slot material is forward and at least one has shadow mode Cutout, so only shadow
    // rays (SHADOW_RAY_MASK) may meet the instance: the TLAS gives a visible one mask 0x04 (InstanceMaskFor).
    bool shadowRaysOnly = false;
    // Every triangle is fully transparent to every ray (forward materials only, none Cutout): no ray sees the instance (mask 0).
    bool unseenByRays = false;

    std::size_t bottomLevelIndex = 0;

    // M5: a masked instance's BLAS with opacity micromaps (RayTracingSceneResources' OMM entries), used instead of the
    // registry's shared BLAS while set. Null: the registry entry (bottomLevelIndex).
    const BottomLevelAccelerationStructure* opacityMicromapBottomLevel = nullptr;

    // Levels of detail: the coarser level the rasterizer draws and its BLAS (RayTracingSceneResources' level cache), which
    // then replaces the registry's. Null: level 0.
    const Mesh* levelMesh = nullptr;
    const BottomLevelAccelerationStructure* levelBottomLevel = nullptr;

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
