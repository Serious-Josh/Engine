#include "BottomLevelAccelerationStructure.h"
#include "BLASMemoryPool.h"
#include "Renderer/TextureMemoryAllocator.h"
#include "Debug/MemoryRegistry.h"
#include "Debug/StreamingTelemetry.h"
#include "BLASGeometryDescription.h"
#include "RayClusters.h"
#include "Core/Log.h"

#include "Renderer/Mesh.h"
#include "Renderer/MeshArena.h"

#if defined(ENGINE_HAS_NVAPI)
#include <dxgi1_4.h>
#include <nvapi.h>
#endif

#include <algorithm>
#include <map>
#include <tuple>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <utility>
#include <limits>
#include <string_view>
#include <atomic>

namespace
{
    std::uint64_t AllocateRetirementIdentity()
    {
        static std::atomic<std::uint64_t> next{1};
        auto value = next.load(std::memory_order_relaxed);
        while (value != UINT64_MAX)
        {
            if (next.compare_exchange_weak(value, value + 1, std::memory_order_relaxed))
            {
                return value;
            }
        }

        return 0; // Never reuse an identity, including across reinitialization.
    }

    bool ValidateCountOverride(
        const Mesh& mesh,
        const RayTracingGeometryCounts& counts)
    {
        const size_t stride = mesh.GetVertexStride();
        const size_t indexSize = sizeof(std::uint32_t);
        const auto maxSize = (std::numeric_limits<size_t>::max)();
        const auto maxCount = (std::numeric_limits<UINT>::max)();

        if (counts.vertexCount == 0 ||
            counts.indexCount == 0 ||
            counts.indexCount % 3 != 0 ||
            counts.vertexCount > maxCount)
        {
            return false;
        }

        if (counts.indexCount > maxCount ||
            stride < sizeof(float) * 3 ||
            stride % sizeof(float) != 0 ||
            counts.vertexCount > maxSize / stride)
        {
            return false;
        }

        if (counts.indexCount > maxSize / indexSize ||
            mesh.GetIndexFormat() != DXGI_FORMAT_R32_UINT)
        {
            return false;
        }

        // Existing BLAS descriptions read FLOAT3 POSITION at byte offset zero.

        bool validPosition = false;

        for (const VertexAttribute& attribute : mesh.GetVertexLayout().GetAttributes())
        {
            if (std::string_view(attribute.semantic ? attribute.semantic : "") == "POSITION" &&
                attribute.semanticIndex == 0 && attribute.type == VertexAttributeType::Float3 && attribute.offset == 0)
            {
                validPosition = true;
                break;
            }
        }

        ID3D12Resource* vertices = mesh.GetVertexBufferResource();

        ID3D12Resource* indices = mesh.GetIndexBufferResource();

        if (!validPosition ||
            !vertices ||
            !indices ||
            mesh.GetVertexBufferAddress() == 0)
        {
            return false;
        }

        if (mesh.GetVertexBufferAddress() % sizeof(float) != 0 ||
            mesh.GetIndexBufferAddress() == 0 ||
            mesh.GetIndexBufferAddress() % indexSize != 0)
        {
            return false;
        }

        const D3D12_RESOURCE_DESC vertexDesc = vertices->GetDesc();

        const D3D12_RESOURCE_DESC indexDesc = indices->GetDesc();
        // CPU meshes do not populate explicit capacity members; resource widths
        // remain the authoritative allocation bounds for those meshes.
        return vertexDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
               indexDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER &&
               counts.vertexCount * stride <= vertexDesc.Width && counts.indexCount * indexSize <= indexDesc.Width &&
               (mesh.GetVertexCapacity() == 0 || counts.vertexCount <= mesh.GetVertexCapacity()) &&
               (mesh.GetIndexCapacity() == 0 || counts.indexCount <= mesh.GetIndexCapacity());
    }

    std::shared_ptr<const BLASMemoryAllocation> AllocateScratch(ID3D12Device5* device, std::uint64_t bytes, std::string& error)
    {
        static const BLASMemoryPool::Settings settings{"BLAS scratch", 0, 0, D3D12_RESOURCE_STATE_COMMON};
        auto scratch = MeshArena::AllocateScratch(device, bytes);
        return scratch ? scratch : BLASMemoryPool::AllocateCommitted(device, settings, bytes, error);
    }

#if defined(ENGINE_HAS_NVAPI)
    // Foliage wind: what an updatable BLAS with opacity micromaps keeps for its refits (the build's NVAPI descriptions).
    struct UpdateMicromaps
    {
        std::vector<NVAPI_D3D12_RAYTRACING_GEOMETRY_DESC_EX> geometries;
        std::vector<std::vector<NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_USAGE_COUNT>> usage;
        NVAPI_D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS_EX inputs{};
    };
#endif
} // namespace

// Foliage wind with Mega Geometry: a source's cluster templates (its clusters' topology, linked micromaps and geometry
// indices, built once and shared by all its poses), which each pose instantiates with its moved positions.
struct ClusterTemplateSet
{
    std::shared_ptr<const BLASMemoryAllocation> storage;
    std::vector<std::uint64_t> templates;
    std::uint64_t bytes = 0;

    ~ClusterTemplateSet();
};

// Foliage wind with Mega Geometry: a cluster pose (BottomLevelAccelerationStructure::RecordClusterPoses). Its storage holds
// the BLAS first, then the room its clusters (CLAS) are instantiated into, so the BLAS never moves.
struct ClusterPoseState
{
#if defined(ENGINE_HAS_NVAPI)
    std::vector<NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_MULTI_INDIRECT_INSTANTIATE_TEMPLATE_ARGS> arguments;
#endif
    std::shared_ptr<ClusterTemplateSet> templates;
    std::shared_ptr<const BLASMemoryAllocation> storage;
    D3D12_GPU_VIRTUAL_ADDRESS bottomLevel = 0;
    D3D12_GPU_VIRTUAL_ADDRESS clusters = 0;
    std::uint64_t scratchBytes = 0;
    std::uint32_t maxTriangles = 0;
    std::uint32_t maxVertices = 0;
    std::uint32_t maxGeometryIndex = 0;
    std::uint32_t triangles = 0;
    std::uint32_t vertices = 0;
    bool micromaps = false;
    bool queued = false;
    std::uint64_t bytes = 0;

    ~ClusterPoseState();
};

namespace
{
    // The memory of all cluster poses and template sets (statistics and the budget).
    std::uint64_t& ClusterPoseBytes()
    {
        static std::uint64_t total = 0;
        return total;
    }

    std::uint64_t ClusterPoseBudget()
    {
        static const std::uint64_t budget = []
        {
            const char* value = std::getenv("ENGINE_WIND_CLUSTER_MIB");
            const long long mebibytes = value && *value ? std::atoll(value) : 96;
            return static_cast<std::uint64_t>((std::max)(mebibytes, 0ll)) << 20u;
        }();
        return budget;
    }

    // The cluster poses to build at the next RecordClusterPoses (render thread only).
    std::vector<std::shared_ptr<ClusterPoseState>>& QueuedClusterPoses()
    {
        static std::vector<std::shared_ptr<ClusterPoseState>> queued;
        return queued;
    }

    void QueueClusterPose(const std::shared_ptr<ClusterPoseState>& pose)
    {
        if(!pose->queued)
        {
            pose->queued = true;
            QueuedClusterPoses().push_back(pose);
        }
    }

    // Template sets by source clusters, index buffer, opacity and micromap linkage.
    using TemplateKey = std::tuple<const RayClusters*, std::uint64_t, bool, std::uint64_t, std::uint64_t>;

    std::map<TemplateKey, std::weak_ptr<ClusterTemplateSet>>& TemplateSets()
    {
        static std::map<TemplateKey, std::weak_ptr<ClusterTemplateSet>> sets;
        return sets;
    }
} // namespace

ClusterTemplateSet::~ClusterTemplateSet()
{
    ClusterPoseBytes() -= bytes;
}

ClusterPoseState::~ClusterPoseState()
{
    ClusterPoseBytes() -= bytes;
}

std::uint64_t BottomLevelAccelerationStructure::GetClusterPoseBytes()
{
    return ClusterPoseBytes();
}

bool BottomLevelAccelerationStructure::Initialize(
    ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commandList,
    const RayTracingBottomLevelDescription& description)
{
    if (!device || !commandList || description.geometries.empty())
    {
        return false;
    }

    m_boundingRadius = description.boundingRadius;
    const auto lifetime = AllocateRetirementIdentity();

    if (lifetime == 0)
    {
        return false;
    }

    if (!InitializeBuild(device, commandList, description))
    {
        return false;
    }

    m_retirementLifetime = lifetime;
    return true;
}

bool BottomLevelAccelerationStructure::InitializeBuild(
    ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commandList,
    const RayTracingBottomLevelDescription& description)
{
    // S0.0 diagnostics: CPU time to allocate and record one BLAS build (not GPU build time).
    const StreamingTelemetry::Scope buildTiming(StreamingTelemetry::Metric::BlasRecordNs, StreamingTelemetry::Metric::BlasBuilds);

    m_allowUpdate = false;
    m_updateGeometries.clear();
    m_updateMicromaps.reset();
    m_clusterPose.reset();

    if (!description.allowUpdate && InitializeClusterBuild(device, commandList, description))
    {
        return true;
    }

    if (description.allowUpdate && InitializeClusterPose(device, commandList, description))
    {
        return true;
    }

    std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometryDescriptions;
    geometryDescriptions.reserve(description.geometries.size());

    for (const RayTracingGeometryDescription& geometry : description.geometries)
    {
        if (!geometry.mesh)
        {
            return false;
        }

        const Mesh& mesh = *geometry.mesh;

        if (geometry.countOverride ? !ValidateCountOverride(mesh, *geometry.countOverride) : !mesh.IsIndexed())
        {
            return false;
        }

        const size_t vertexCount = geometry.countOverride ? geometry.countOverride->vertexCount : mesh.GetVertexCount();

        const size_t indexCount = geometry.countOverride ? geometry.countOverride->indexCount : mesh.GetIndexCount();

        BLASTriangleGeometryInputs inputs{};
        inputs.vertexAddress = mesh.GetVertexBufferAddress();
        inputs.vertexStride = mesh.GetVertexStride();
        inputs.vertexCount = vertexCount;
        inputs.indexAddress = mesh.GetIndexBufferAddress();
        inputs.indexFormat = mesh.GetIndexFormat();
        inputs.indexCount = indexCount;
        inputs.opaque = geometry.opaque;

        D3D12_RAYTRACING_GEOMETRY_DESC geometryDescription{};

        // Previously a count above UINT_MAX was silently truncated into a corrupt
        // descriptor; it now fails before any allocation or recording.
        if (!BuildBLASTriangleGeometryDescription(inputs, geometryDescription))
        {
            return false;
        }

        geometryDescriptions.push_back(geometryDescription);
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS buildInputs;
    buildInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;

    buildInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    buildInputs.NumDescs = static_cast<UINT>(geometryDescriptions.size());
    buildInputs.pGeometryDescs = geometryDescriptions.data();
    buildInputs.Flags = BLASBuildFlags(description.buildPreference);

    if (description.allowCompaction && !description.allowUpdate)
    {
        buildInputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
    }

    if (description.allowUpdate)
    {
        buildInputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
    }

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuildInfo{};

    // M5: a geometry with opacity micromaps is an NVAPI OMM triangle geometry, so the whole BLAS is described, sized and
    // built through NVAPI's Ex calls (the D3D12 geometry descriptions above are its triangle parts; the build flags are the
    // same bits). Compaction is the ordinary D3D12 copy.
    const bool micromaps = std::any_of(description.geometries.begin(), description.geometries.end(),
        [](const RayTracingGeometryDescription& geometry) { return geometry.opacityMicromaps != nullptr; });
#if defined(ENGINE_HAS_NVAPI)
    std::vector<NVAPI_D3D12_RAYTRACING_GEOMETRY_DESC_EX> micromapGeometries;
    std::vector<std::vector<NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_USAGE_COUNT>> micromapUsage;
    NVAPI_D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS_EX micromapInputs{};
#endif

    if (micromaps)
    {
#if defined(ENGINE_HAS_NVAPI)
        micromapGeometries.resize(geometryDescriptions.size());
        micromapUsage.resize(geometryDescriptions.size());

        for (std::size_t index = 0; index < geometryDescriptions.size(); ++index)
        {
            const RayTracingOpacityMicromapAttachment* attachment = description.geometries[index].opacityMicromaps;
            NVAPI_D3D12_RAYTRACING_GEOMETRY_DESC_EX& geometry = micromapGeometries[index];
            geometry.flags = geometryDescriptions[index].Flags;

            if (!attachment)
            {
                geometry.type = NVAPI_D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES_EX;
                geometry.triangles = geometryDescriptions[index].Triangles;
                continue;
            }

            if (attachment->indexBufferAddress == 0)
            {
                return false;
            }

            for (const RayTracingOpacityMicromapUsage& usage : attachment->usage)
            {
                NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_USAGE_COUNT count{};
                count.count = usage.count;
                count.subdivisionLevel = usage.subdivisionLevel;
                count.format = static_cast<NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT>(usage.format);
                micromapUsage[index].push_back(count);
            }

            geometry.type = NVAPI_D3D12_RAYTRACING_GEOMETRY_TYPE_OMM_TRIANGLES_EX;
            geometry.ommTriangles.triangles = geometryDescriptions[index].Triangles;
            auto& linkage = geometry.ommTriangles.ommAttachment;
            linkage.opacityMicromapIndexBuffer = {attachment->indexBufferAddress, sizeof(std::int32_t)};
            linkage.opacityMicromapIndexFormat = DXGI_FORMAT_R32_UINT;
            linkage.opacityMicromapBaseLocation = 0;
            linkage.opacityMicromapArray = attachment->arrayAddress;
            linkage.numOMMUsageCounts = static_cast<NvU32>(micromapUsage[index].size());
            linkage.pOMMUsageCounts = micromapUsage[index].empty() ? nullptr : micromapUsage[index].data();
        }

        micromapInputs.type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        micromapInputs.flags = static_cast<NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS_EX>(buildInputs.Flags);
        micromapInputs.numDescs = static_cast<NvU32>(micromapGeometries.size());
        micromapInputs.descsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        micromapInputs.geometryDescStrideInBytes = sizeof(NVAPI_D3D12_RAYTRACING_GEOMETRY_DESC_EX);
        micromapInputs.pGeometryDescs = micromapGeometries.data();

        NVAPI_GET_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO_EX_PARAMS prebuild{};
        prebuild.version = NVAPI_GET_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO_EX_PARAMS_VER;
        prebuild.pDesc = &micromapInputs;
        prebuild.pInfo = &prebuildInfo;
        const StreamingTelemetry::SampleScope sample(StreamingTelemetry::Sample::BlasSizes);

        if (NvAPI_D3D12_GetRaytracingAccelerationStructurePrebuildInfoEx(device, &prebuild) != NVAPI_OK)
        {
            return false;
        }
#else
        return false;
#endif
    }
    else
    {
        const StreamingTelemetry::SampleScope sample(StreamingTelemetry::Sample::BlasSizes);
        device->GetRaytracingAccelerationStructurePrebuildInfo(&buildInputs, &prebuildInfo);
    }

    if (prebuildInfo.ResultDataMaxSizeInBytes == 0 || prebuildInfo.ScratchDataSizeInBytes == 0)
    {
        return false;
    }

    // Requested sizes: the scratch, a range of the scratch pool (MeshArena.h), and a result, which is a 256-byte-aligned range
    // of a BLAS memory pool block, or a committed buffer of its own without a pool.
    StreamingTelemetry::Add(StreamingTelemetry::Metric::BlasAllocations, 2);
    StreamingTelemetry::Add(StreamingTelemetry::Metric::BlasResultBytes, prebuildInfo.ResultDataMaxSizeInBytes);
    StreamingTelemetry::Add(StreamingTelemetry::Metric::BlasScratchBytes, prebuildInfo.ScratchDataSizeInBytes);

    // Scratch and pool blocks in Engine-owned memory (TextureMemoryAllocator.h), activated below before the build;
    // committed otherwise.
    const TextureMemoryAllocator::ActivatedBufferScope placement;
    std::string allocationError;
    // An updatable BLAS keeps its scratch for its refits, which may need more than the build.
    m_scratch = AllocateScratch(device, description.allowUpdate ? (std::max)(prebuildInfo.ScratchDataSizeInBytes,
        prebuildInfo.UpdateScratchDataSizeInBytes) : prebuildInfo.ScratchDataSizeInBytes, allocationError);

    if (!m_scratch)
    {
        Log::Error("BLAS scratch: " + allocationError);
        Shutdown();

        return false;
    }

    m_result = BLASMemoryPool::Allocate(description.memoryPool, device, prebuildInfo.ResultDataMaxSizeInBytes,
                                        allocationError);

    if (!m_result)
    {
        Log::Error(allocationError);
        Shutdown();
        return false;
    }

    const StreamingTelemetry::SampleScope buildSample(StreamingTelemetry::Sample::BlasBuildCalls);
    // A reused range needs only the aliasing barrier: the build writes the scratch and the result in full. A pool block is
    // activated by its first BLAS (later calls do nothing).
    TextureMemoryAllocator::RecordActivation(commandList, m_scratch->GetResource(), D3D12_RESOURCE_STATE_COMMON);
    TextureMemoryAllocator::RecordActivation(commandList, m_result->GetResource(),
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDescription{};
    buildDescription.Inputs = buildInputs;
    buildDescription.ScratchAccelerationStructureData = m_scratch->GetGPUAddress();

    buildDescription.DestAccelerationStructureData = m_result->GetGPUAddress();

    if (micromaps)
    {
#if defined(ENGINE_HAS_NVAPI)
        NVAPI_D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC_EX build{};
        build.destAccelerationStructureData = buildDescription.DestAccelerationStructureData;
        build.inputs = micromapInputs;
        build.scratchAccelerationStructureData = buildDescription.ScratchAccelerationStructureData;
        NVAPI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_EX_PARAMS parameters{};
        parameters.version = NVAPI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_EX_PARAMS_VER;
        parameters.pDesc = &build;

        if (NvAPI_D3D12_BuildRaytracingAccelerationStructureEx(commandList, &parameters) != NVAPI_OK)
        {
            Log::Error("Failed to record an opacity-micromap BLAS build (NVAPI).");
            Shutdown();
            return false;
        }
#endif
    }
    else
    {
        commandList->BuildRaytracingAccelerationStructure(&buildDescription, 0, nullptr);
    }

    // The barrier names the container buffer, so it also orders this build before builds or traversals of other BLASes
    // in the same pool block, which is what NVIDIA's guidance asks for.
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = m_result->GetResource();

    commandList->ResourceBarrier(1, &barrier);

    m_awaitingCompaction = description.allowCompaction && !description.allowUpdate;

    if (description.allowUpdate)
    {
        m_allowUpdate = true;
        m_updateGeometries = std::move(geometryDescriptions);
        m_updateFlags = buildInputs.Flags;

#if defined(ENGINE_HAS_NVAPI)
        // The NVAPI descriptions point into the usage lists, whose storage moves along with the outer vector.
        if (micromaps)
        {
            auto kept = std::make_shared<UpdateMicromaps>();
            kept->geometries = std::move(micromapGeometries);
            kept->usage = std::move(micromapUsage);
            kept->inputs = micromapInputs;
            kept->inputs.pGeometryDescs = kept->geometries.data();
            m_updateMicromaps = std::move(kept);
        }
#endif
    }

    return true;
}

bool BottomLevelAccelerationStructure::Refit(ID3D12GraphicsCommandList4* commandList, bool barrier)
{
    // Mega Geometry: built again from its moved clusters with the other queued poses (RecordClusterPoses).
    if (m_clusterPose)
    {
        QueueClusterPose(m_clusterPose);
        return true;
    }

    if (!commandList || !m_allowUpdate || !m_result || !m_scratch || m_updateGeometries.empty())
    {
        return false;
    }

#if defined(ENGINE_HAS_NVAPI)
    // With opacity micromaps: the same NVAPI geometry (the micromap linkage unchanged), updated in place.
    if (m_updateMicromaps)
    {
        const auto& kept = *static_cast<const UpdateMicromaps*>(m_updateMicromaps.get());
        NVAPI_D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC_EX build{};
        build.destAccelerationStructureData = m_result->GetGPUAddress();
        build.sourceAccelerationStructureData = m_result->GetGPUAddress();
        build.scratchAccelerationStructureData = m_scratch->GetGPUAddress();
        build.inputs = kept.inputs;
        build.inputs.flags = static_cast<NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS_EX>(
            m_updateFlags | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE);
        NVAPI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_EX_PARAMS parameters{};
        parameters.version = NVAPI_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_EX_PARAMS_VER;
        parameters.pDesc = &build;

        if (NvAPI_D3D12_BuildRaytracingAccelerationStructureEx(commandList, &parameters) != NVAPI_OK)
        {
            return false;
        }

        if (barrier)
        {
            D3D12_RESOURCE_BARRIER uav{};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = m_result->GetResource();
            commandList->ResourceBarrier(1, &uav);
        }

        return true;
    }
#endif

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC update{};
    update.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
    update.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    update.Inputs.NumDescs = static_cast<UINT>(m_updateGeometries.size());
    update.Inputs.pGeometryDescs = m_updateGeometries.data();
    update.Inputs.Flags = m_updateFlags | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
    update.SourceAccelerationStructureData = m_result->GetGPUAddress();
    update.DestAccelerationStructureData = m_result->GetGPUAddress();
    update.ScratchAccelerationStructureData = m_scratch->GetGPUAddress();
    commandList->BuildRaytracingAccelerationStructure(&update, 0, nullptr);

    // As after a build: orders it before traversals and other builds in the same pool block.
    if (barrier)
    {
        D3D12_RESOURCE_BARRIER uav{};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = m_result->GetResource();
        commandList->ResourceBarrier(1, &uav);
    }

    return true;
}

bool BottomLevelAccelerationStructure::InitializeClusterBuild(
    ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commandList,
    const RayTracingBottomLevelDescription& description)
{
    if (!RayClusters::Enabled() || description.geometries.size() != 1)
    {
        return false;
    }

    const RayTracingGeometryDescription& geometry = description.geometries.front();
    const RayClusters* const source = geometry.mesh && !geometry.countOverride ? geometry.mesh->GetRayClusters() : nullptr;

    if (!source || source->clusters.empty() || source->corners.size() != geometry.mesh->GetIndexCount())
    {
        return false;
    }

#if defined(ENGINE_HAS_NVAPI)
    using ClusterArguments = NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_MULTI_INDIRECT_TRIANGLE_CLUSTER_ARGS;
    using BottomLevelArguments = NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_MULTI_INDIRECT_CLUSTER_ARGS;
    using Operation = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_DESC;
    using Requirements = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_REQUIREMENTS_INFO;

    const auto clusterCount = static_cast<NvU32>(source->clusters.size());
    const RayTracingOpacityMicromapAttachment* const micromaps = geometry.opacityMicromaps;
    const auto flags = static_cast<NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_FLAGS>(
        NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_FLAG_FAST_TRACE |
        (micromaps ? NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_FLAG_ALLOW_OMM : 0));

    // First the clusters, wherever the driver puts them, then the BLAS of them at the start of the result.
    Operation clusters{};
    clusters.inputs.maxArgCount = clusterCount;
    clusters.inputs.flags = flags;
    clusters.inputs.type = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_TYPE_BUILD_CLAS_FROM_TRIANGLES;
    clusters.inputs.mode = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_MODE_IMPLICIT_DESTINATIONS;
    auto& triangles = clusters.inputs.trianglesDesc;
    triangles.vertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
    triangles.maxUniqueGeometryCountPerArg = 1;
    triangles.maxTotalTriangleCount = static_cast<NvU32>(source->corners.size() / 3);
    triangles.maxTotalVertexCount = static_cast<NvU32>(source->positions.size() / 3);

    for (const RayClusters::Cluster& cluster : source->clusters)
    {
        triangles.maxGeometryIndexValue = (std::max<NvU32>)(triangles.maxGeometryIndexValue, cluster.firstTriangle);
        triangles.maxTriangleCountPerArg = (std::max<NvU32>)(triangles.maxTriangleCountPerArg, cluster.triangleCount);
        triangles.maxVertexCountPerArg = (std::max<NvU32>)(triangles.maxVertexCountPerArg, cluster.vertexCount);
    }

    Operation bottomLevel{};
    bottomLevel.inputs.maxArgCount = 1;
    bottomLevel.inputs.flags = flags;
    bottomLevel.inputs.type = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_TYPE_BUILD_BLAS_FROM_CLAS;
    bottomLevel.inputs.mode = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_MODE_EXPLICIT_DESTINATIONS;
    bottomLevel.inputs.clasDesc = {clusterCount, clusterCount};

    const auto query = [&](const Operation& operation, Requirements& requirements)
    {
        NVAPI_GET_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_REQUIREMENTS_INFO_PARAMS parameters{};
        parameters.version = NVAPI_GET_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_REQUIREMENTS_INFO_PARAMS_VER;
        parameters.pInput = &operation.inputs;
        parameters.pInfo = &requirements;
        return NvAPI_D3D12_GetRaytracingMultiIndirectClusterOperationRequirementsInfo(device, &parameters) == NVAPI_OK &&
            requirements.resultDataMaxSizeInBytes != 0;
    };

    Requirements clusterNeeds{};
    Requirements bottomLevelNeeds{};

    if (!query(clusters, clusterNeeds) || !query(bottomLevel, bottomLevelNeeds))
    {
        return false;
    }

    const auto align = [](std::uint64_t bytes) { return (bytes + 255) / 256 * 256; };

    // The result, the scratch and the CPU-written inputs, each in one allocation.
    const std::uint64_t clustersInResult = align(bottomLevelNeeds.resultDataMaxSizeInBytes);
    const std::uint64_t bottomLevelScratch = align(clusterNeeds.scratchDataSizeInBytes);
    const std::uint64_t addressesInScratch = bottomLevelScratch + align(bottomLevelNeeds.scratchDataSizeInBytes);
    const std::uint64_t sizesInScratch = addressesInScratch + align(clusterCount * sizeof(std::uint64_t));
    const std::uint64_t bottomLevelSizeInScratch = sizesInScratch + align(clusterCount * sizeof(std::uint32_t));
    const std::uint64_t bottomLevelInInputs = align(clusterCount * sizeof(ClusterArguments));
    const std::uint64_t destinationInInputs = bottomLevelInInputs + align(sizeof(BottomLevelArguments));
    const std::uint64_t positionsInInputs = destinationInInputs + align(sizeof(std::uint64_t));
    const std::uint64_t cornersInInputs = positionsInInputs + align(source->positions.size() * sizeof(float));

    const TextureMemoryAllocator::ActivatedBufferScope placement;
    std::string error;
    const auto result = BLASMemoryPool::Allocate(description.memoryPool, device,
        clustersInResult + clusterNeeds.resultDataMaxSizeInBytes, error);
    const auto scratch = AllocateScratch(device, bottomLevelSizeInScratch + 256, error);

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC inputDescription{};
    inputDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    inputDescription.Width = cornersInInputs + align(source->corners.size());
    inputDescription.Height = 1;
    inputDescription.DepthOrArraySize = 1;
    inputDescription.MipLevels = 1;
    inputDescription.SampleDesc.Count = 1;
    inputDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const auto inputs = std::make_shared<Microsoft::WRL::ComPtr<ID3D12Resource>>();
    std::byte* mapped = nullptr;

    if (!result || !scratch || FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &inputDescription,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(inputs->GetAddressOf()))) ||
        FAILED((*inputs)->Map(0, nullptr, reinterpret_cast<void**>(&mapped))))
    {
        Log::Warning("Mega Geometry: a mesh falls back to a triangle BLAS. " + error);
        return false;
    }

    MemoryRegistry::TrackResource(inputs->Get(), MemoryCategory::UploadReadback);
    const D3D12_GPU_VIRTUAL_ADDRESS inputAddress = (*inputs)->GetGPUVirtualAddress();
    std::vector<ClusterArguments> arguments(clusterCount);

    for (std::size_t index = 0; index < arguments.size(); ++index)
    {
        const RayClusters::Cluster& cluster = source->clusters[index];
        ClusterArguments& argument = arguments[index];
        argument.clusterId = static_cast<NvU32>(index);
        argument.triangleCount = cluster.triangleCount;
        argument.vertexCount = cluster.vertexCount;
        argument.indexFormat = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_INDEX_FORMAT_8BIT;
        argument.baseGeometryIndexAndFlags = cluster.firstTriangle | (geometry.opaque ?
            static_cast<NvU32>(NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_GEOMETRY_FLAG_OPAQUE) : 0u);
        argument.vertexBufferStride = 3 * sizeof(float);
        argument.vertexBuffer = inputAddress + positionsInInputs + cluster.firstVertex * 3ull * sizeof(float);
        argument.indexBuffer = inputAddress + cornersInInputs + cluster.firstTriangle * 3ull;

        if (micromaps)
        {
            argument.opacityMicromapIndexFormat = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_INDEX_FORMAT_32BIT;
            argument.opacityMicromapArray = micromaps->arrayAddress;
            argument.opacityMicromapIndexBuffer = micromaps->indexBufferAddress + cluster.firstTriangle * 4ull;
        }
    }

    const BottomLevelArguments bottomLevelArguments{clusterCount, 0, scratch->GetGPUAddress() + addressesInScratch};
    const D3D12_GPU_VIRTUAL_ADDRESS destination = result->GetGPUAddress();
    std::memcpy(mapped, arguments.data(), arguments.size() * sizeof(ClusterArguments));
    std::memcpy(mapped + bottomLevelInInputs, &bottomLevelArguments, sizeof(bottomLevelArguments));
    std::memcpy(mapped + destinationInInputs, &destination, sizeof(destination));
    std::memcpy(mapped + positionsInInputs, source->positions.data(), source->positions.size() * sizeof(float));
    std::memcpy(mapped + cornersInInputs, source->corners.data(), source->corners.size());
    (*inputs)->Unmap(0, nullptr);

    TextureMemoryAllocator::RecordActivation(commandList, scratch->GetResource(), D3D12_RESOURCE_STATE_COMMON);
    TextureMemoryAllocator::RecordActivation(commandList, result->GetResource(),
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);

    clusters.batchResultData = result->GetGPUAddress() + clustersInResult;
    clusters.batchScratchData = scratch->GetGPUAddress();
    clusters.destinationAddressArray = {scratch->GetGPUAddress() + addressesInScratch, sizeof(std::uint64_t)};
    clusters.resultSizeArray = {scratch->GetGPUAddress() + sizesInScratch, sizeof(std::uint32_t)};
    clusters.indirectArgArray = {inputAddress, sizeof(ClusterArguments)};

    bottomLevel.batchScratchData = scratch->GetGPUAddress() + bottomLevelScratch;
    bottomLevel.destinationAddressArray = {inputAddress + destinationInInputs, sizeof(std::uint64_t)};
    bottomLevel.resultSizeArray = {scratch->GetGPUAddress() + bottomLevelSizeInScratch, sizeof(std::uint32_t)};
    bottomLevel.indirectArgArray = {inputAddress + bottomLevelInInputs, sizeof(BottomLevelArguments)};

    const auto record = [&](const Operation& operation)
    {
        NVAPI_RAYTRACING_EXECUTE_MULTI_INDIRECT_CLUSTER_OPERATION_PARAMS parameters{};
        parameters.version = NVAPI_RAYTRACING_EXECUTE_MULTI_INDIRECT_CLUSTER_OPERATION_PARAMS_VER;
        parameters.pDesc = &operation;

        if (NvAPI_D3D12_RaytracingExecuteMultiIndirectClusterOperation(commandList, &parameters) != NVAPI_OK)
        {
            return false;
        }

        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        commandList->ResourceBarrier(1, &barrier);
        return true;
    };

    const bool recorded = record(clusters) && record(bottomLevel);
    MeshArena::ReleaseAfterRecording(scratch);
    MeshArena::ReleaseAfterRecording(inputs);

    if (!recorded)
    {
        MeshArena::ReleaseAfterRecording(result);
        Log::Warning("Mega Geometry: NVAPI refused a mesh, which falls back to a triangle BLAS.");
        return false;
    }

    m_result = result;
    m_awaitingCompaction = false;
    return true;
#else
    return false;
#endif
}

namespace
{
    // Wind cluster poses can drop low mantissa bits of their (object-space) positions: ENGINE_WIND_CLUSTER_TRUNCATE (0-16,
    // default 0). NVAPI's worst-case sizes ignore it, so it saves no memory here.
    std::uint32_t ClusterPoseTruncation()
    {
        static const std::uint32_t bits = []
        {
            const char* value = std::getenv("ENGINE_WIND_CLUSTER_TRUNCATE");
            return value && *value ? static_cast<std::uint32_t>(std::clamp(std::atoi(value), 0, 16)) : 0u;
        }();
        return bits;
    }
} // namespace

bool BottomLevelAccelerationStructure::InitializeClusterPose(ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commandList, const RayTracingBottomLevelDescription& description)
{
    if (!RayClusters::Enabled() || description.geometries.size() != 1)
    {
        return false;
    }

    const RayTracingGeometryDescription& geometry = description.geometries.front();

    if (!geometry.mesh || geometry.countOverride || !geometry.mesh->IsWindPose())
    {
        return false;
    }

    const Mesh::WindClusterInputs inputs = geometry.mesh->GetWindClusterInputs();

    if (!inputs.clusters || inputs.clusters->clusters.empty())
    {
        return false;
    }

#if defined(ENGINE_HAS_NVAPI)
    using TemplateArguments = NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_MULTI_INDIRECT_TRIANGLE_TEMPLATE_ARGS;
    using Operation = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_DESC;
    using Requirements = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_REQUIREMENTS_INFO;

    const RayClusters& source = *inputs.clusters;
    const RayTracingOpacityMicromapAttachment* const micromaps = geometry.opacityMicromaps;
    auto state = std::make_shared<ClusterPoseState>();
    state->micromaps = micromaps != nullptr;

    for (const RayClusters::Cluster& cluster : source.clusters)
    {
        state->maxTriangles = (std::max)(state->maxTriangles, cluster.triangleCount);
        state->maxVertices = (std::max)(state->maxVertices, cluster.vertexCount);
        state->maxGeometryIndex = (std::max)(state->maxGeometryIndex, cluster.firstTriangle);
        state->triangles += cluster.triangleCount;
        state->vertices += cluster.vertexCount;
    }

    const auto clusterCount = static_cast<NvU32>(source.clusters.size());
    const auto flags = static_cast<NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_FLAGS>(
        NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_FLAG_FAST_TRACE |
        (micromaps ? NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_FLAG_ALLOW_OMM : 0));

    const auto describe = [&](Operation& operation, NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_TYPE type,
        NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_MODE mode, NvU32 count, bool one)
    {
        operation.inputs.maxArgCount = count;
        operation.inputs.flags = flags;
        operation.inputs.type = type;
        operation.inputs.mode = mode;
        auto& triangles = operation.inputs.trianglesDesc;
        triangles.vertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        triangles.maxUniqueGeometryCountPerArg = 1;
        triangles.maxGeometryIndexValue = state->maxGeometryIndex;
        triangles.maxTriangleCountPerArg = state->maxTriangles;
        triangles.maxVertexCountPerArg = state->maxVertices;
        triangles.maxTotalTriangleCount = one ? state->maxTriangles : state->triangles;
        triangles.maxTotalVertexCount = one ? state->maxVertices : state->vertices;
        triangles.minPositionTruncateBitCount = ClusterPoseTruncation();
    };

    const auto query = [&](const Operation& operation, Requirements& requirements)
    {
        NVAPI_GET_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_REQUIREMENTS_INFO_PARAMS parameters{};
        parameters.version = NVAPI_GET_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_REQUIREMENTS_INFO_PARAMS_VER;
        parameters.pInput = &operation.inputs;
        parameters.pInfo = &requirements;
        return NvAPI_D3D12_GetRaytracingMultiIndirectClusterOperationRequirementsInfo(device, &parameters) == NVAPI_OK &&
            requirements.resultDataMaxSizeInBytes != 0;
    };

    const auto record = [&](const Operation& operation)
    {
        NVAPI_RAYTRACING_EXECUTE_MULTI_INDIRECT_CLUSTER_OPERATION_PARAMS parameters{};
        parameters.version = NVAPI_RAYTRACING_EXECUTE_MULTI_INDIRECT_CLUSTER_OPERATION_PARAMS_VER;
        parameters.pDesc = &operation;
        return NvAPI_D3D12_RaytracingExecuteMultiIndirectClusterOperation(commandList, &parameters) == NVAPI_OK;
    };

    const auto align = [](std::uint64_t bytes) { return (bytes + 255) / 256 * 256; };
    std::string error;

    // The pose: its BLAS, then the room its clusters are instantiated into (the most this pose's instantiation takes; NVAPI's
    // worst case, several times what a cluster really takes).
    Operation instantiation{};
    describe(instantiation, NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_TYPE_INSTANTIATE_CLUSTER_TEMPLATES,
        NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_MODE_IMPLICIT_DESTINATIONS, clusterCount, false);
    Operation bottomLevel{};
    bottomLevel.inputs.maxArgCount = 1;
    bottomLevel.inputs.flags = flags;
    bottomLevel.inputs.type = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_TYPE_BUILD_BLAS_FROM_CLAS;
    bottomLevel.inputs.mode = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_MODE_EXPLICIT_DESTINATIONS;
    bottomLevel.inputs.clasDesc = {clusterCount, clusterCount};
    Requirements instantiationNeeds{};
    Requirements bottomLevelNeeds{};

    if (!query(instantiation, instantiationNeeds) || !query(bottomLevel, bottomLevelNeeds))
    {
        return false;
    }

    const std::uint64_t bottomLevelBytes = align(bottomLevelNeeds.resultDataMaxSizeInBytes);
    const std::uint64_t clusterBytes = align(instantiationNeeds.resultDataMaxSizeInBytes);

    // The cluster poses' memory budget (ENGINE_WIND_CLUSTER_MIB, default 96 MiB): a pose past it refits instead.
    const auto withinBudget = [&](std::uint64_t bytes)
    {
        return ClusterPoseBytes() + bytes <= ClusterPoseBudget();
    };

    // The source's templates: found, or built now (before any instantiation in this recording).
    const TemplateKey key{&source, inputs.corners, geometry.opaque, micromaps ? micromaps->arrayAddress : 0,
        micromaps ? micromaps->indexBufferAddress : 0};

    if (const auto found = TemplateSets().find(key); found != TemplateSets().end())
    {
        state->templates = found->second.lock();
    }

    if (state->templates && !withinBudget(bottomLevelBytes + clusterBytes))
    {
        return false;
    }

    if (!state->templates)
    {
        Operation one{};
        Operation all{};
        describe(one, NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_TYPE_BUILD_CLUSTER_TEMPLATES_FROM_TRIANGLES,
            NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_MODE_EXPLICIT_DESTINATIONS, 1, true);
        describe(all, NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_TYPE_BUILD_CLUSTER_TEMPLATES_FROM_TRIANGLES,
            NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_MODE_EXPLICIT_DESTINATIONS, clusterCount, false);
        Requirements oneNeeds{};
        Requirements allNeeds{};

        if (!query(one, oneNeeds) || !query(all, allNeeds))
        {
            return false;
        }

        const std::uint64_t slot = (oneNeeds.resultDataMaxSizeInBytes + 31) / 32 * 32;

        if (!withinBudget(slot * clusterCount + bottomLevelBytes + clusterBytes))
        {
            return false;
        }

        auto set = std::make_shared<ClusterTemplateSet>();
        {
            const TextureMemoryAllocator::ActivatedBufferScope placement;
            set->storage = BLASMemoryPool::Allocate(description.memoryPool, device, slot * clusterCount, error);
        }

        const std::uint64_t destinationsInInputs = align(clusterCount * sizeof(TemplateArguments));
        const std::uint64_t inputBytes = destinationsInInputs + align(clusterCount * sizeof(std::uint64_t));
        const auto scratch = AllocateScratch(device, align(allNeeds.scratchDataSizeInBytes) + align(clusterCount * 4), error);
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC inputDescription{};
        inputDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        inputDescription.Width = inputBytes;
        inputDescription.Height = 1;
        inputDescription.DepthOrArraySize = 1;
        inputDescription.MipLevels = 1;
        inputDescription.SampleDesc.Count = 1;
        inputDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        const auto upload = std::make_shared<Microsoft::WRL::ComPtr<ID3D12Resource>>();
        std::byte* mapped = nullptr;

        if (!set->storage || !scratch || FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
                &inputDescription, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(upload->GetAddressOf()))) ||
            FAILED((*upload)->Map(0, nullptr, reinterpret_cast<void**>(&mapped))))
        {
            Log::Warning("Foliage wind: a pose falls back to refits (no memory for its cluster templates). " + error);
            return false;
        }

        set->bytes = slot * clusterCount;
        ClusterPoseBytes() += set->bytes;
        set->templates.resize(clusterCount);
        std::vector<TemplateArguments> arguments(clusterCount);

        for (std::size_t index = 0; index < source.clusters.size(); ++index)
        {
            const RayClusters::Cluster& part = source.clusters[index];
            TemplateArguments& argument = arguments[index];
            argument.clusterId = static_cast<NvU32>(index);
            argument.triangleCount = part.triangleCount;
            argument.vertexCount = part.vertexCount;
            argument.indexFormat = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_INDEX_FORMAT_8BIT;
            argument.positionTruncateBitCount = ClusterPoseTruncation();
            argument.baseGeometryIndexAndFlags = part.firstTriangle | (geometry.opaque ?
                static_cast<NvU32>(NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_GEOMETRY_FLAG_OPAQUE) : 0u);
            argument.vertexBufferStride = 3 * sizeof(float);
            argument.indexBuffer = inputs.corners + part.firstTriangle * 3ull;
            // The pose's positions now: they only help the template's layout (none are stored in it).
            argument.vertexBuffer = inputs.positions + part.firstVertex * 3ull * sizeof(float);

            if (micromaps)
            {
                argument.opacityMicromapIndexFormat = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_INDEX_FORMAT_32BIT;
                argument.opacityMicromapArray = micromaps->arrayAddress;
                argument.opacityMicromapIndexBuffer = micromaps->indexBufferAddress + part.firstTriangle * 4ull;
            }

            set->templates[index] = set->storage->GetGPUAddress() + slot * index;
        }

        std::memcpy(mapped, arguments.data(), arguments.size() * sizeof(TemplateArguments));
        std::memcpy(mapped + destinationsInInputs, set->templates.data(), set->templates.size() * sizeof(std::uint64_t));
        (*upload)->Unmap(0, nullptr);
        MemoryRegistry::TrackResource(upload->Get(), MemoryCategory::UploadReadback);
        TextureMemoryAllocator::RecordActivation(commandList, set->storage->GetResource(),
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
        TextureMemoryAllocator::RecordActivation(commandList, scratch->GetResource(), D3D12_RESOURCE_STATE_COMMON);

        const D3D12_GPU_VIRTUAL_ADDRESS inputAddress = (*upload)->GetGPUVirtualAddress();
        all.batchScratchData = scratch->GetGPUAddress();
        all.destinationAddressArray = {inputAddress + destinationsInInputs, sizeof(std::uint64_t)};
        all.resultSizeArray = {scratch->GetGPUAddress() + align(allNeeds.scratchDataSizeInBytes), sizeof(std::uint32_t)};
        all.indirectArgArray = {inputAddress, sizeof(TemplateArguments)};
        const bool recorded = record(all);
        MeshArena::ReleaseAfterRecording(scratch);
        MeshArena::ReleaseAfterRecording(upload);

        if (!recorded)
        {
            Log::Warning("Foliage wind: NVAPI refused a pose's cluster templates; it falls back to refits.");
            return false;
        }

        // The templates before the instantiations that read them.
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        commandList->ResourceBarrier(1, &barrier);

        std::erase_if(TemplateSets(), [](const auto& entry) { return entry.second.expired(); });
        TemplateSets()[key] = set;
        state->templates = std::move(set);
    }

    {
        const TextureMemoryAllocator::ActivatedBufferScope placement;
        state->storage = BLASMemoryPool::Allocate(description.memoryPool, device, bottomLevelBytes + clusterBytes, error);
    }

    if (!state->storage)
    {
        Log::Warning("Foliage wind: a pose falls back to refits (no memory for its clusters). " + error);
        return false;
    }

    TextureMemoryAllocator::RecordActivation(commandList, state->storage->GetResource(),
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    state->bottomLevel = state->storage->GetGPUAddress();
    state->clusters = state->bottomLevel + bottomLevelBytes;
    state->scratchBytes = align(instantiationNeeds.scratchDataSizeInBytes);
    state->bytes = bottomLevelBytes + clusterBytes;
    ClusterPoseBytes() += state->bytes;
    state->arguments.resize(clusterCount);

    for (std::size_t index = 0; index < source.clusters.size(); ++index)
    {
        auto& argument = state->arguments[index];
        argument.clusterIdOffset = 0;
        argument.geometryIndexOffset = 0;
        argument.clusterTemplate = state->templates->templates[index];
        argument.vertexBuffer = {inputs.positions + source.clusters[index].firstVertex * 3ull * sizeof(float),
            3 * sizeof(float)};
    }

    m_result = state->storage;
    m_scratch.reset();
    m_awaitingCompaction = false;
    m_allowUpdate = true;
    m_clusterPose = state;
    QueueClusterPose(state);
    return true;
#else
    (void)device;
    (void)commandList;
    return false;
#endif
}

bool BottomLevelAccelerationStructure::RecordClusterPoses(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList)
{
    std::vector<std::shared_ptr<ClusterPoseState>> poses = std::move(QueuedClusterPoses());
    QueuedClusterPoses().clear();

    for (const auto& pose : poses)
    {
        pose->queued = false;
    }

    if (poses.empty() || !device || !commandList)
    {
        return false;
    }

#if defined(ENGINE_HAS_NVAPI)
    using InstantiateArguments = NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_MULTI_INDIRECT_INSTANTIATE_TEMPLATE_ARGS;
    using BottomLevelArguments = NVAPI_D3D12_RAYTRACING_ACCELERATION_STRUCTURE_MULTI_INDIRECT_CLUSTER_ARGS;
    using Operation = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_DESC;
    using Requirements = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_REQUIREMENTS_INFO;

    const auto align = [](std::uint64_t bytes) { return (bytes + 255) / 256 * 256; };
    std::uint64_t clusterCount = 0;
    std::uint32_t maxClustersPerPose = 0;
    bool micromaps = false;

    for (const auto& pose : poses)
    {
        clusterCount += pose->arguments.size();
        maxClustersPerPose = (std::max)(maxClustersPerPose, static_cast<std::uint32_t>(pose->arguments.size()));
        micromaps = micromaps || pose->micromaps;
    }

    const auto flagsOf = [](bool omm)
    {
        return static_cast<NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_FLAGS>(
            NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_FLAG_FAST_TRACE |
            (omm ? NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_FLAG_ALLOW_OMM : 0));
    };

    Operation bottomLevels{};
    bottomLevels.inputs.maxArgCount = static_cast<NvU32>(poses.size());
    bottomLevels.inputs.flags = flagsOf(micromaps);
    bottomLevels.inputs.type = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_TYPE_BUILD_BLAS_FROM_CLAS;
    bottomLevels.inputs.mode = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_MODE_EXPLICIT_DESTINATIONS;
    bottomLevels.inputs.clasDesc = {static_cast<NvU32>(clusterCount), maxClustersPerPose};
    Requirements bottomLevelNeeds{};
    {
        NVAPI_GET_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_REQUIREMENTS_INFO_PARAMS parameters{};
        parameters.version = NVAPI_GET_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_REQUIREMENTS_INFO_PARAMS_VER;
        parameters.pInput = &bottomLevels.inputs;
        parameters.pInfo = &bottomLevelNeeds;

        if (NvAPI_D3D12_GetRaytracingMultiIndirectClusterOperationRequirementsInfo(device, &parameters) != NVAPI_OK)
        {
            Log::Warning("Foliage wind: NVAPI refused the cluster pose builds' sizes.");
            return false;
        }
    }

    // Upload: each pose's instantiation arguments, then the BLASes' arguments and destinations. Scratch: each pose's
    // instantiation scratch, its clusters' addresses (written by the instantiation, read by its BLAS) and sizes, then the
    // BLAS build's scratch and sizes.
    std::vector<std::uint64_t> argumentOffsets(poses.size());
    std::vector<std::uint64_t> scratchOffsets(poses.size());
    std::uint64_t inputBytes = 0;
    std::uint64_t scratchBytes = 0;

    for (std::size_t index = 0; index < poses.size(); ++index)
    {
        const ClusterPoseState& pose = *poses[index];
        argumentOffsets[index] = inputBytes;
        inputBytes += align(pose.arguments.size() * sizeof(InstantiateArguments));
        scratchOffsets[index] = scratchBytes;
        scratchBytes += pose.scratchBytes + align(pose.arguments.size() * sizeof(std::uint64_t)) +
            align(pose.arguments.size() * sizeof(std::uint32_t));
    }

    const std::uint64_t bottomLevelsInInputs = inputBytes;
    const std::uint64_t destinationsInInputs = bottomLevelsInInputs + align(poses.size() * sizeof(BottomLevelArguments));
    inputBytes = destinationsInInputs + align(poses.size() * sizeof(std::uint64_t));
    const std::uint64_t bottomLevelScratch = scratchBytes;
    scratchBytes += align(bottomLevelNeeds.scratchDataSizeInBytes) + align(poses.size() * sizeof(std::uint32_t));

    std::string error;
    const auto scratch = AllocateScratch(device, scratchBytes, error);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC inputDescription{};
    inputDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    inputDescription.Width = inputBytes;
    inputDescription.Height = 1;
    inputDescription.DepthOrArraySize = 1;
    inputDescription.MipLevels = 1;
    inputDescription.SampleDesc.Count = 1;
    inputDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const auto inputs = std::make_shared<Microsoft::WRL::ComPtr<ID3D12Resource>>();
    std::byte* mapped = nullptr;

    if (!scratch || FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &inputDescription,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(inputs->GetAddressOf()))) ||
        FAILED((*inputs)->Map(0, nullptr, reinterpret_cast<void**>(&mapped))))
    {
        Log::Warning("Foliage wind: no memory for this frame's cluster pose builds. " + error);
        return false;
    }

    MemoryRegistry::TrackResource(inputs->Get(), MemoryCategory::UploadReadback);
    const D3D12_GPU_VIRTUAL_ADDRESS inputAddress = (*inputs)->GetGPUVirtualAddress();
    const D3D12_GPU_VIRTUAL_ADDRESS scratchAddress = scratch->GetGPUAddress();
    TextureMemoryAllocator::RecordActivation(commandList, scratch->GetResource(), D3D12_RESOURCE_STATE_COMMON);

    const auto record = [&](const Operation& operation)
    {
        NVAPI_RAYTRACING_EXECUTE_MULTI_INDIRECT_CLUSTER_OPERATION_PARAMS parameters{};
        parameters.version = NVAPI_RAYTRACING_EXECUTE_MULTI_INDIRECT_CLUSTER_OPERATION_PARAMS_VER;
        parameters.pDesc = &operation;
        return NvAPI_D3D12_RaytracingExecuteMultiIndirectClusterOperation(commandList, &parameters) == NVAPI_OK;
    };

    // Every pose's instantiation (each writes only its own room and scratch, so they overlap on the GPU).
    bool recorded = true;

    for (std::size_t index = 0; index < poses.size() && recorded; ++index)
    {
        const ClusterPoseState& pose = *poses[index];
        const auto count = static_cast<NvU32>(pose.arguments.size());
        std::memcpy(mapped + argumentOffsets[index], pose.arguments.data(), count * sizeof(InstantiateArguments));

        const D3D12_GPU_VIRTUAL_ADDRESS poseScratch = scratchAddress + scratchOffsets[index];
        const D3D12_GPU_VIRTUAL_ADDRESS addresses = poseScratch + pose.scratchBytes;
        const D3D12_GPU_VIRTUAL_ADDRESS sizes = addresses + align(count * sizeof(std::uint64_t));

        Operation instantiation{};
        instantiation.inputs.maxArgCount = count;
        instantiation.inputs.flags = flagsOf(pose.micromaps);
        instantiation.inputs.type = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_TYPE_INSTANTIATE_CLUSTER_TEMPLATES;
        instantiation.inputs.mode = NVAPI_D3D12_RAYTRACING_MULTI_INDIRECT_CLUSTER_OPERATION_MODE_IMPLICIT_DESTINATIONS;
        auto& triangles = instantiation.inputs.trianglesDesc;
        triangles.vertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        triangles.maxUniqueGeometryCountPerArg = 1;
        triangles.maxGeometryIndexValue = pose.maxGeometryIndex;
        triangles.maxTriangleCountPerArg = pose.maxTriangles;
        triangles.maxVertexCountPerArg = pose.maxVertices;
        triangles.maxTotalTriangleCount = pose.triangles;
        triangles.maxTotalVertexCount = pose.vertices;
        triangles.minPositionTruncateBitCount = ClusterPoseTruncation();
        instantiation.batchResultData = pose.clusters;
        instantiation.batchScratchData = poseScratch;
        instantiation.destinationAddressArray = {addresses, sizeof(std::uint64_t)};
        instantiation.resultSizeArray = {sizes, sizeof(std::uint32_t)};
        instantiation.indirectArgArray = {inputAddress + argumentOffsets[index], sizeof(InstantiateArguments)};
        recorded = record(instantiation);

        const BottomLevelArguments arguments{count, 0, addresses};
        std::memcpy(mapped + bottomLevelsInInputs + index * sizeof(BottomLevelArguments), &arguments, sizeof(arguments));
        std::memcpy(mapped + destinationsInInputs + index * sizeof(std::uint64_t), &pose.bottomLevel, sizeof(std::uint64_t));
    }

    (*inputs)->Unmap(0, nullptr);

    // Every UAV access: the clusters (pool blocks shared with other BLASes) and their addresses before the BLAS builds, the
    // BLASes before traversals and later builds.
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;

    if (recorded)
    {
        commandList->ResourceBarrier(1, &barrier);
        bottomLevels.batchScratchData = scratchAddress + bottomLevelScratch;
        bottomLevels.destinationAddressArray = {inputAddress + destinationsInInputs, sizeof(std::uint64_t)};
        bottomLevels.resultSizeArray = {scratchAddress + bottomLevelScratch + align(bottomLevelNeeds.scratchDataSizeInBytes),
            sizeof(std::uint32_t)};
        bottomLevels.indirectArgArray = {inputAddress + bottomLevelsInInputs, sizeof(BottomLevelArguments)};
        recorded = record(bottomLevels);
    }

    commandList->ResourceBarrier(1, &barrier);
    MeshArena::ReleaseAfterRecording(scratch);
    MeshArena::ReleaseAfterRecording(inputs);

    // The memory of poses dropped since they were queued stays until this recording completed.
    for (const auto& pose : poses)
    {
        MeshArena::ReleaseAfterRecording(pose->storage);
        MeshArena::ReleaseAfterRecording(pose->templates);
    }

    if (!recorded)
    {
        Log::Warning("Foliage wind: NVAPI refused the cluster pose builds.");
    }

    return recorded;
#else
    return false;
#endif
}

std::shared_ptr<const BLASMemoryAllocation> BottomLevelAccelerationStructure::RecordCompactedCopy(ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commandList, BLASMemoryPool* pool, D3D12_GPU_VIRTUAL_ADDRESS source,
    std::uint64_t compactedBytes)
{
    if (!device || !commandList || source == 0 || compactedBytes == 0)
    {
        return nullptr;
    }

    // As for a build: a new pool block is placed in Engine-owned memory and activated before its first write.
    const TextureMemoryAllocator::ActivatedBufferScope placement;
    std::string allocationError;
    auto compacted = BLASMemoryPool::Allocate(pool, device, compactedBytes, allocationError);

    if (!compacted)
    {
        Log::Warning("BLAS compaction skipped: " + allocationError);
        return nullptr;
    }

    TextureMemoryAllocator::RecordActivation(commandList, compacted->GetResource(),
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
    commandList->CopyRaytracingAccelerationStructure(compacted->GetGPUAddress(), source,
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = compacted->GetResource();
    commandList->ResourceBarrier(1, &barrier);
    return compacted;
}

std::shared_ptr<const BLASMemoryAllocation> BottomLevelAccelerationStructure::AdoptCompactedResult(
    std::shared_ptr<const BLASMemoryAllocation> compacted)
{
    // The build finished before its size was read back, so its scratch is idle.
    m_scratch.reset();

    m_awaitingCompaction = false;
    std::swap(m_result, compacted);
    return compacted;
}

bool BottomLevelAccelerationStructure::Rebuild(
    ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commandList,
    const RayTracingBottomLevelDescription& description)
{
    if (!device || !commandList || !m_result || m_retirementLifetime == 0)
    {
        return false;
    }

    m_boundingRadius = description.boundingRadius;
    BottomLevelAccelerationStructure replacement;

    const auto batchID = AllocateRetirementIdentity();

    if (batchID == 0)
    {
        return false;
    }

    // Reserve CPU storage before recording replacement commands/ownership swap.

    m_retiredBatches.reserve(m_retiredBatches.size() + 1);

    if (!replacement.InitializeBuild(device, commandList, description))
    {
        return false;
    }

    std::swap(m_result, replacement.m_result);
    std::swap(m_scratch, replacement.m_scratch);
    m_awaitingCompaction = replacement.m_awaitingCompaction;
    m_allowUpdate = replacement.m_allowUpdate;
    m_updateGeometries = std::move(replacement.m_updateGeometries);
    m_updateMicromaps = std::move(replacement.m_updateMicromaps);
    m_clusterPose = std::move(replacement.m_clusterPose);
    m_updateFlags = replacement.m_updateFlags;

    // Retain the previous BLAS resources until the renderer
    // establishes that the GPU has finished using them.

    m_retiredBatches.push_back({{m_retirementLifetime, batchID}, std::move(replacement.m_result),
        std::move(replacement.m_scratch)});

    replacement.Shutdown();

    return true;
}

void BottomLevelAccelerationStructure::ReleaseRetiredResources()
{
    StreamingTelemetry::Add(StreamingTelemetry::Metric::BlasRetirementReleases, m_retiredBatches.size());

    // Clearing the batches drops their result and scratch references.
    m_retiredBatches.clear();
}

BLASRetirementBatchIdentity BottomLevelAccelerationStructure::GetExclusiveRetirementBatch() const
{
    return m_retiredBatches.size() == 1 ? m_retiredBatches.front().identity : BLASRetirementBatchIdentity{};
}

bool BottomLevelAccelerationStructure::ValidateRetirementBatch(BLASRetirementBatchIdentity identity) const
{
    const auto current = GetExclusiveRetirementBatch();

    return identity.ownerLifetime != 0 && identity.ownerLifetime == m_retirementLifetime &&
           identity.ownerLifetime == current.ownerLifetime && identity.batchID != 0 &&
           identity.batchID == current.batchID;
}

bool BottomLevelAccelerationStructure::ReleaseRetirementBatch(
    BLASRetirementBatchIdentity identity,
    bool gpuCompletionConfirmed,
    bool referencesSafe)
{
    if (!gpuCompletionConfirmed || !referencesSafe || !ValidateRetirementBatch(identity))
    {
        return false;
    }

    // Validation proves exactly one batch; never select an arbitrary batch.
    m_retiredBatches.clear();
    return true;
}

void BottomLevelAccelerationStructure::Shutdown()
{
    ReleaseRetiredResources();
    m_retirementLifetime = 0;
    m_awaitingCompaction = false;
    m_allowUpdate = false;
    m_updateGeometries.clear();
    m_updateMicromaps.reset();
    m_clusterPose.reset();

    m_scratch.reset();
    m_result.reset();
}

D3D12_GPU_VIRTUAL_ADDRESS BottomLevelAccelerationStructure::GetGPUAddress() const
{
    if (!m_result)
    {
        return 0;
    }

    return m_result->GetGPUAddress();
}

ID3D12Resource* BottomLevelAccelerationStructure::GetResource() const
{
    if (!m_result)
    {
        return nullptr;
    }

    return m_result->GetResource();
}
