#include "Renderer/Displacement/DisplacementPass.h"

#include "../SceneDepth.h"
#include "Core/Log.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Displacement/DisplacementMeshData.h"
#include "Renderer/Material.h"
#include "Renderer/Mesh.h"
#include "Renderer/ResourceUploader.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/ShaderData.h"
#include "Renderer/Texture.h"
#include "Renderer/TextureMemoryAllocator.h"
#include "Renderer/UploadBuffer.h"
#include "Renderer/Vertex.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <span>
#include <string>

namespace
{
    // DisplacementCommon.hlsli's records and counters.
    constexpr std::uint32_t NodeBytes = 144;
    constexpr std::uint32_t CounterDraws = 64;
    constexpr std::uint32_t CounterDrawStride = 16;
    constexpr std::uint32_t DrawPatchArguments = 4;
    constexpr std::uint32_t DrawFlatArguments = 8;
    constexpr std::uint32_t CounterLeaves = 2;
    constexpr std::uint32_t CounterFlats = 3;
    constexpr std::uint32_t CounterDroppedNodes = 4;
    constexpr std::uint32_t CounterDroppedLeaves = 5;
    constexpr std::uint32_t CounterDroppedFlats = 6;
    constexpr std::uint32_t CounterDeepest = 7;
    constexpr std::uint32_t CounterCulledTriangles = 16;
    // DisplacementSelect.hlsl.
    constexpr std::uint32_t SelectGroupSize = 64;
    constexpr std::uint32_t ScatterArgumentSlot = 24;
    constexpr std::uint32_t ArgumentBytes = (ScatterArgumentSlot + 1) * 16;
    // DisplacementCommon.hlsli: DisplacementCornerWords uints per welded vertex of the corner table.
    constexpr std::uint32_t CornerEntryBytes = 20 * 4;
    // DisplacementEvaluate.hlsli.
    constexpr std::uint32_t MaximumTreeDepth = 21;
    constexpr std::uint32_t LatticeBits = 24;
    constexpr std::uint32_t FadeOpenEdges = 1;
    constexpr std::uint32_t FadeSeams = 2;
    constexpr std::uint32_t TwoSided = 4;

    std::uint32_t FadeFlags(const DisplacementPass::GeometrySettings& geometry)
    {
        return (geometry.openEdgeFade ? FadeOpenEdges : 0u) | (geometry.seamFade ? FadeSeams : 0u);
    }

    float Reciprocal(float value, float fallback)
    {
        return std::isfinite(value) && value > 0.0f ? 1.0f / value : fallback;
    }

    static_assert(sizeof(Matrix4) == 64);

    struct MeshConstants
    {
        float fieldCamera[4];
        float fieldLimits[4];
        float previousFieldCamera[4];
        float previousFieldLimits[4];
        std::uint32_t drawBufferIndex;
        std::uint32_t leafBufferIndex;
        std::uint32_t flatBufferIndex;
        std::uint32_t counterBufferIndex;
        std::uint32_t leafIndexBufferIndex;
        std::uint32_t cornerBufferIndex;
        std::uint32_t padding[2];
    };
    static_assert(sizeof(MeshConstants) == 96);

    struct PyramidConstants
    {
        std::uint32_t sourceIndex;
        std::uint32_t targetIndex;
        std::uint32_t targetWidth;
        std::uint32_t targetHeight;
        std::uint32_t sourceWidth;
        std::uint32_t sourceHeight;
        float quantizationSteps;
        std::uint32_t padding;
    };

    void Barrier(ID3D12GraphicsCommandList* commandList, ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after, UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        barrier.Transition.Subresource = subresource;
        commandList->ResourceBarrier(1, &barrier);
    }

    void UavBarrier(ID3D12GraphicsCommandList* commandList)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = nullptr;
        commandList->ResourceBarrier(1, &barrier);
    }

    // The camera's half of the detail field (DisplacementField): position, focal pixels, T_px, A_geo, the error threshold.
    void Field(const Matrix4& view, const Matrix4& viewProjection, std::uint32_t renderHeight, float smallestEdge,
        float geometryRange, float errorThreshold, float camera[4], float limits[4])
    {
        // The view is a rigid world-to-camera transform: the camera is at -R^T t.
        for(int axis = 0; axis < 3; ++axis)
        {
            camera[axis] = -(view.m[0][axis] * view.m[0][3] + view.m[1][axis] * view.m[1][3] + view.m[2][axis] * view.m[2][3]);
        }

        // The projection's [1][1] is the length of the view projection's second row (the view is a rotation).
        const float focal = std::sqrt(viewProjection.m[1][0] * viewProjection.m[1][0] +
            viewProjection.m[1][1] * viewProjection.m[1][1] + viewProjection.m[1][2] * viewProjection.m[1][2]);
        camera[3] = focal * 0.5f * static_cast<float>(renderHeight);
        limits[0] = smallestEdge;
        limits[1] = geometryRange;
        limits[2] = errorThreshold;
        limits[3] = 0.0f;
    }

    // As DisplacementDepthLimit.
    std::uint32_t DepthLimit(float extent, float uvScaleU, float uvScaleV, std::uint32_t width, std::uint32_t height)
    {
        const float texels = extent * (std::max)(std::abs(uvScaleU) * static_cast<float>(width),
            std::abs(uvScaleV) * static_cast<float>(height));
        const auto limit = static_cast<std::uint32_t>(std::ceil(std::log2((std::max)(texels, 1.0f)))) + 1u;
        return std::clamp(limit, 1u, LatticeBits);
    }

    bool SixteenBitHeights(DXGI_FORMAT format)
    {
        switch(format)
        {
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return true;
        default:
            return false;
        }
    }
}

struct DisplacementPass::DrawRecord
{
    float transform[12];
    float previousTransform[12];
    float heightScale;
    float heightBias;
    float uvScale[2];
    float uvOffset[2];
    std::uint32_t heightWidth;
    std::uint32_t heightHeight;
    std::uint32_t pyramidIndex;
    std::uint32_t pyramidLevelCount;
    std::uint32_t surfaceFlags;
    std::uint32_t triangleBufferIndex;
    std::uint32_t cornerBase;
    std::uint32_t firstTriangle;
    std::uint32_t triangleCount;
    std::uint32_t firstInitThread;
    float gateHeight;
    float edgeScale;
    float morphSlope;
    std::uint32_t heightTextureIndex;
    std::uint32_t heightLevelCount;
    // To 192 bytes (DisplacementCommon.hlsli's DisplacementDraw).
    std::uint32_t padding[3];
};

struct DisplacementPass::SelectConstants
{
    float fieldCamera[4];
    float fieldLimits[4];
    float previousFieldCamera[4];
    float previousFieldLimits[4];
    float frustumPlanes[6][4];
    Matrix4 hizViewProjection;
    std::uint32_t hizIndex;
    std::uint32_t hizLevelCount;
    std::uint32_t hizSize[2];
    std::uint32_t hizLevels[16][4];
    std::uint32_t hizValid;
    std::uint32_t drawBufferIndex;
    std::uint32_t drawCount;
    std::uint32_t initThreadCount;
    std::uint32_t nodeBufferIndex0;
    std::uint32_t nodeBufferIndex1;
    std::uint32_t leafBufferIndex;
    std::uint32_t flatBufferIndex;
    std::uint32_t counterBufferIndex;
    std::uint32_t leafIndexBufferIndex;
    std::uint32_t nodeCapacity;
    std::uint32_t leafCapacity;
    std::uint32_t flatCapacity;
    std::uint32_t cornerBufferIndex;
    std::uint32_t argumentBufferIndex;
    std::uint32_t oddArgumentBufferIndex;
};

struct DisplacementPass::RayMesh
{
    enum class State
    {
        Queued,
        Selecting,
        Ready,
        Failed
    };

    RayMeshRequest request;
    State state = State::Queued;
    float edge = 0.0f;
    std::uint32_t attempts = 0;
    // Skipped: too coarse to help (MaximumEdgeCoarsening); traced as its base mesh without a warning.
    bool tooCoarse = false;
    SelectionBuffers buffers;
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    std::uint64_t stepSerial = 0;
    std::uint64_t lastUsedSerial = 0;
    // The pyramids the selection's draw records name (an emission re-selects if one changed).
    std::vector<unsigned int> pyramids;
    std::uint32_t leaves = 0;
    std::uint32_t flats = 0;
    std::unique_ptr<Mesh> mesh;
    std::uint64_t bytes = 0;
    std::uint64_t triangles = 0;
};

DisplacementPass::DisplacementPass() = default;

DisplacementPass::~DisplacementPass()
{
    Shutdown();
}

namespace
{
    // ENGINE_DISPLACEMENT_ANGLE_SPLIT=1: the viewing-angle-aware split rule (DisplacementEvaluate.hlsli,
    // DISPLACEMENT_ANGLE_SPLIT), an experiment, off by default.
    // ENGINE_DISPLACEMENT_RESIDUAL=0: displaced pixels skip the residual parallax march (a comparison switch).
    struct DisplacementShaderFiles
    {
        bool angle = false;
        bool residual = true;
        const char* selectFile = nullptr;
        const char* meshFile = nullptr;
        const char* pixelFile = nullptr;
    };

    DisplacementShaderFiles ReadDisplacementShaderFiles()
    {
        DisplacementShaderFiles files;
        const char* angleSplit = std::getenv("ENGINE_DISPLACEMENT_ANGLE_SPLIT");
        files.angle = angleSplit && angleSplit[0] == '1';
        files.selectFile = files.angle ? "DisplacementSelectAngle.hlsl" : "DisplacementSelect.hlsl";
        files.meshFile = files.angle ? "DisplacementMeshAngle.hlsl" : "DisplacementMesh.hlsl";
        const char* residualSwitch = std::getenv("ENGINE_DISPLACEMENT_RESIDUAL");
        files.residual = !(residualSwitch && residualSwitch[0] == '0');
        files.pixelFile = files.residual ? "DisplacementMesh.hlsl" : "DisplacementMeshNoResidual.hlsl";
        return files;
    }

    // The mesh shaders compact triangles per wave of at least 32 lanes.
    bool DisplacementMeshShadersAvailable(ID3D12Device* device)
    {
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 waves{};
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 options{};
        return device && SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &waves, sizeof(waves))) &&
            waves.WaveLaneCountMin >= 32 &&
            SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options, sizeof(options))) &&
            options.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
    }

    // Every pipeline of the pass, in DisplacementPass::PreparedPipelines::compute's order: corner clear, corner heights, select
    // init, select split, leaf prefix, leaf scatter, pyramid first, pyramid next, build select init, build select split, build
    // emit patches, build emit flats.
    bool CreateDisplacementPipelines(ID3D12Device* device, ShaderLibrary& shaders, const PipelineDescription& opaque,
        const PipelineDescription& twoSided, const DisplacementShaderFiles& files,
        const std::array<ComputePipeline*, DisplacementPass::PreparedPipelines::ComputeCount>& computePipelines,
        std::array<Pipeline, DisplacementPass::VariantCount>& patchPipelines,
        std::array<Pipeline, DisplacementPass::VariantCount>& flatPipelines)
    {
        const auto compute = [&](ComputePipeline& pipeline, const char* path, const char* entry)
        {
            ComputePipelineDescription description{};
            description.computeShader = shaders.Load({path, entry, ShaderStage::Compute});
            description.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
            description.rootParameters.push_back({RootParameterType::Constants, 1, 4, D3D12_SHADER_VISIBILITY_ALL});
            // DisplacementCommon.hlsli's displacementHeightSampler (the vertices' true heights).
            description.staticSamplers.push_back(PathTraceMaterialSampler(9));
            description.persistentCache = true;
            return description.computeShader && pipeline.Initialize(device, description);
        };

        const char* const selectFile = files.selectFile;
        bool created = compute(*computePipelines[0], "DisplacementSelect.hlsl", "CornerClear") &&
            compute(*computePipelines[1], "DisplacementSelect.hlsl", "CornerHeights") &&
            compute(*computePipelines[2], selectFile, "SelectInit") &&
            compute(*computePipelines[3], selectFile, "SelectSplit") &&
            compute(*computePipelines[4], "DisplacementSelect.hlsl", "LeafPrefix") &&
            compute(*computePipelines[5], "DisplacementSelect.hlsl", "LeafScatter") &&
            compute(*computePipelines[6], "HeightPyramidBuild.hlsl", "BuildFirstLevel") &&
            compute(*computePipelines[7], "HeightPyramidBuild.hlsl", "BuildNextLevel") &&
            compute(*computePipelines[8], "DisplacementSelectStatic.hlsl", "SelectInit") &&
            compute(*computePipelines[9], "DisplacementSelectStatic.hlsl", "SelectSplit") &&
            compute(*computePipelines[10], "DisplacementBuild.hlsl", "BuildEmitPatches") &&
            compute(*computePipelines[11], "DisplacementBuild.hlsl", "BuildEmitFlats");

        static constexpr const char* PixelShaders[DisplacementPass::VariantCount] = {"PSMainParallax", "PSMainParallaxMasked",
            "PSMainParallaxTwoSided", "PSMainParallaxMaskedTwoSided"};

        for(unsigned int variant = 0; created && variant < DisplacementPass::VariantCount; ++variant)
        {
            for(unsigned int kind = 0; created && kind < 2; ++kind)
            {
                PipelineDescription description = (variant & DisplacementPass::VariantTwoSided) != 0u ? twoSided : opaque;
                // The drawn triangles are the relief's upper-bound shell, whose own winding says nothing about the surface's
                // facing: nothing is culled, and Triangle.hlsl (TRIANGLE_DISPLACEMENT) faces each pixel by its base triangle and
                // drops the pixels of a single-sided material's base triangles seen from behind.
                description.cullMode = D3D12_CULL_MODE_NONE;
                description.vertexShader = nullptr;
                description.vertexLayout = nullptr;
                description.amplificationShader = nullptr;
                description.meshShader = shaders.Load({files.meshFile, kind == 0 ? "MSPatch" : "MSFlat", ShaderStage::Mesh});
                // DisplacementCommon.hlsli's displacementHeightSampler (the vertices' true heights).
                description.additionalSamplers.push_back(PathTraceMaterialSampler(9));
                description.pixelShader = shaders.Load({files.pixelFile, PixelShaders[variant], ShaderStage::Pixel});
                description.rootParameters.clear();
                description.rootParameters.push_back({RootParameterType::Constants, 0, DisplacementPass::MaterialRootConstants + 1,
                    D3D12_SHADER_VISIBILITY_ALL});
                description.rootParameters.push_back({RootParameterType::ConstantBuffer, 1, 0, D3D12_SHADER_VISIBILITY_ALL});
                description.rootParameters.push_back({RootParameterType::ConstantBuffer, 2, 0, D3D12_SHADER_VISIBILITY_ALL});
                description.rootParameters.push_back({RootParameterType::ConstantBuffer, 4, 0, D3D12_SHADER_VISIBILITY_ALL});
                Pipeline& pipeline = kind == 0 ? patchPipelines[variant] : flatPipelines[variant];
                created = description.meshShader && description.pixelShader && pipeline.Initialize(device, description);
            }
        }

        return created;
    }
}

DisplacementPass::PreparedPipelines::~PreparedPipelines()
{
    Shutdown();
}

void DisplacementPass::PreparedPipelines::Shutdown()
{
    for(ComputePipeline& pipeline : compute)
    {
        pipeline.Shutdown();
    }

    for(unsigned int variant = 0; variant < VariantCount; ++variant)
    {
        patch[variant].Shutdown();
        flat[variant].Shutdown();
    }

    created = false;
}

bool DisplacementPass::PreparePipelines(ID3D12Device* device, ShaderLibrary& shaders, const PipelineDescription& opaque,
    const PipelineDescription& twoSided, PreparedPipelines& prepared)
{
    prepared.Shutdown();

    if(!DisplacementMeshShadersAvailable(device))
    {
        return false;
    }

    const DisplacementShaderFiles files = ReadDisplacementShaderFiles();
    std::array<ComputePipeline*, PreparedPipelines::ComputeCount> compute{};

    for(std::size_t index = 0; index < compute.size(); ++index)
    {
        compute[index] = &prepared.compute[index];
    }

    if(!CreateDisplacementPipelines(device, shaders, opaque, twoSided, files, compute, prepared.patch, prepared.flat))
    {
        prepared.Shutdown();
        return false;
    }

    prepared.meshFile = files.meshFile;
    prepared.pixelFile = files.pixelFile;
    prepared.created = true;
    return true;
}

bool DisplacementPass::Initialize(ID3D12Device* device, ID3D12CommandQueue* queue, ShaderLibrary& shaders, DescriptorHeap& heap,
    const PipelineDescription& opaque, const PipelineDescription& twoSided, PreparedPipelines* prepared)
{
    Shutdown();
    m_heap = &heap;

    if(!DisplacementMeshShadersAvailable(device))
    {
        Log::Warning("Close-range displacement: mesh shaders are unavailable; displaced materials use parallax mapping.");
        return false;
    }

    const DisplacementShaderFiles files = ReadDisplacementShaderFiles();

    if(!files.residual)
    {
        Log::Info("Close-range displacement: residual parallax march off (ENGINE_DISPLACEMENT_RESIDUAL=0).");
    }

    if(files.angle)
    {
        Log::Info("Close-range displacement: viewing-angle-aware split rule (ENGINE_DISPLACEMENT_ANGLE_SPLIT).");
    }

    const std::array<ComputePipeline*, PreparedPipelines::ComputeCount> computePipelines = {&m_cornerClear, &m_cornerHeights,
        &m_selectInit, &m_selectSplit, &m_leafPrefix, &m_leafScatter, &m_pyramidFirst, &m_pyramidNext, &m_buildSelectInit,
        &m_buildSelectSplit, &m_buildEmitPatches, &m_buildEmitFlats};
    bool created = false;

    // H1: the worker's pipelines, created from the same descriptions and shader files (the switches are read once per process).
    if(prepared && prepared->created && prepared->meshFile == files.meshFile && prepared->pixelFile == files.pixelFile)
    {
        for(std::size_t index = 0; index < computePipelines.size(); ++index)
        {
            computePipelines[index]->CopyFrom(prepared->compute[index]);
        }

        for(unsigned int variant = 0; variant < VariantCount; ++variant)
        {
            m_patchPipelines[variant].Swap(prepared->patch[variant]);
            m_flatPipelines[variant].Swap(prepared->flat[variant]);
        }

        prepared->Shutdown();
        created = true;
    }
    else
    {
        created = CreateDisplacementPipelines(device, shaders, opaque, twoSided, files, computePipelines, m_patchPipelines,
            m_flatPipelines);
    }

    m_shaders = &shaders;
    m_meshFile = files.meshFile;
    m_pixelFile = files.pixelFile;

    if(created)
    {
        D3D12_INDIRECT_ARGUMENT_DESC dispatch{};
        dispatch.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC signature{};
        signature.ByteStride = 16;
        signature.NumArgumentDescs = 1;
        signature.pArgumentDescs = &dispatch;
        created = SUCCEEDED(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&m_dispatchSignature)));

        D3D12_INDIRECT_ARGUMENT_DESC dispatchMesh{};
        dispatchMesh.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
        signature.pArgumentDescs = &dispatchMesh;
        created = created && SUCCEEDED(device->CreateCommandSignature(&signature, nullptr,
            IID_PPV_ARGS(&m_dispatchMeshSignature)));
    }

    if(created)
    {
        D3D12_HEAP_PROPERTIES readbackHeap{};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.Width = ReadbackWords * sizeof(std::uint32_t);
        description.Height = 1;
        description.DepthOrArraySize = 1;
        description.MipLevels = 1;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        for(auto& readback : m_readback)
        {
            created = created && SUCCEEDED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &description,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));
        }

        description.Width = ReadbackSlots * StampsPerSlot * sizeof(std::uint64_t);
        created = created && SUCCEEDED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &description,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_timestampReadback)));

        D3D12_QUERY_HEAP_DESC queries{};
        queries.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        queries.Count = ReadbackSlots * StampsPerSlot;
        created = created && SUCCEEDED(device->CreateQueryHeap(&queries, IID_PPV_ARGS(&m_queries)));
        created = created && queue && SUCCEEDED(queue->GetTimestampFrequency(&m_timestampFrequency));
    }

    if(!created)
    {
        Log::Warning("Close-range displacement: the pass could not be created; displaced materials use parallax mapping.");
        Shutdown();
        return false;
    }

    // ENGINE_DISPLACEMENT_EDGE_PIXELS: the starting T_px (3-12).
    if(const char* value = std::getenv("ENGINE_DISPLACEMENT_EDGE_PIXELS"))
    {
        m_settings.smallestEdgePixels = std::clamp(static_cast<float>(std::atof(value)), 3.0f, 12.0f);
        m_edgeOverride = true;
    }

    // ENGINE_DISPLACEMENT_RANGE_PIXELS: the starting A_geo (1-16; with ENGINE_DISPLACEMENT_GUARD=0, reproduces a level
    // the quality guard reaches).
    if(const char* value = std::getenv("ENGINE_DISPLACEMENT_RANGE_PIXELS"))
    {
        m_settings.geometryRangePixels = std::clamp(static_cast<float>(std::atof(value)), 1.0f, 16.0f);
    }

    // ENGINE_DISPLACEMENT_ERROR: the error rule's threshold as a share of T_px (0: off, the edge rule alone; a comparison
    // switch).
    if(const char* value = std::getenv("ENGINE_DISPLACEMENT_ERROR"))
    {
        m_settings.errorShare = std::clamp(static_cast<float>(std::atof(value)), 0.0f, 4.0f);
    }

    // ENGINE_DISPLACEMENT_GUARD=0: no quality guard (fixed T_px and A_geo, for measurements).
    if(const char* value = std::getenv("ENGINE_DISPLACEMENT_GUARD"))
    {
        m_settings.qualityGuard = value[0] != '0';
    }

    m_initialized = true;
    return true;
}

void DisplacementPass::Shutdown()
{
    for(Pyramid& pyramid : m_pyramids)
    {
        ReleasePyramid(pyramid);
    }

    m_pyramids.clear();

    for(Retired& retired : m_retired)
    {
        retired.buffer.Shutdown();
        ReleasePyramid(retired.pyramid);
    }

    m_retired.clear();
    m_retiredStaging.clear();
    m_frame.draws.Shutdown();
    m_frame.counters.Shutdown();
    m_frame.arguments.Shutdown();
    m_frame.oddArguments.Shutdown();
    m_frame.nodes[0].Shutdown();
    m_frame.nodes[1].Shutdown();
    m_frame.leaves.Shutdown();
    m_frame.flats.Shutdown();
    m_frame.order.Shutdown();
    m_frame.corners.Shutdown();
    m_frame.drawCapacity = 0;
    m_frame.cornerCapacity = 0;

    for(auto& [key, entry] : m_rayMeshes)
    {
        RetireBuffers(entry->buffers, 0);

        if(entry->mesh)
        {
            entry->mesh->Shutdown();
        }
    }

    m_rayMeshes.clear();

    for(RetiredRayMesh& retired : m_retiredRayMeshes)
    {
        retired.mesh->Shutdown();
    }

    m_retiredRayMeshes.clear();
    m_rayStatistics = {};

    for(Retired& retired : m_retired)
    {
        retired.buffer.Shutdown();
    }

    m_retired.clear();

    for(ComputePipeline* pipeline : {&m_cornerClear, &m_cornerHeights, &m_selectInit, &m_selectSplit,
        &m_leafPrefix, &m_leafScatter, &m_pyramidFirst, &m_pyramidNext, &m_buildSelectInit, &m_buildSelectSplit,
        &m_buildEmitPatches, &m_buildEmitFlats})
    {
        pipeline->Shutdown();
    }

    for(unsigned int variant = 0; variant < VariantCount; ++variant)
    {
        m_patchPipelines[variant].Shutdown();
        m_flatPipelines[variant].Shutdown();
    }

    for(unsigned int mode = 0; mode < ViewModeCount; ++mode)
    {
        for(unsigned int variant = 0; variant < VariantCount; ++variant)
        {
            m_viewModePatchPipelines[mode][variant].Shutdown();
            m_viewModeFlatPipelines[mode][variant].Shutdown();
        }
    }

    m_viewModePipelinesTried = {};
    m_viewModeDraws.clear();
    m_viewModeFrameSerial = ~0ull;

    m_dispatchSignature.Reset();
    m_dispatchMeshSignature.Reset();

    for(auto& readback : m_readback)
    {
        readback.Reset();
    }

    m_timestampReadback.Reset();
    m_queries.Reset();
    m_initialized = false;
}

void DisplacementPass::ReleasePyramid(Pyramid& pyramid)
{
    if(m_heap)
    {
        if(pyramid.srv != UINT32_MAX)
        {
            m_heap->Free(pyramid.srv);
        }

        for(unsigned int index : pyramid.levelSRVs)
        {
            m_heap->Free(index);
        }

        for(unsigned int index : pyramid.levelUAVs)
        {
            m_heap->Free(index);
        }
    }

    pyramid = {};
}

void DisplacementPass::RetireBuffer(Buffer& buffer, std::uint64_t serial)
{
    if(buffer.GetResource())
    {
        Retired retired;
        retired.buffer = std::move(buffer);
        retired.serial = serial;
        m_retired.push_back(std::move(retired));
    }
}

void DisplacementPass::RecordUploads(ID3D12GraphicsCommandList* commandList, DeferredBufferUploadBatch& batch,
    std::optional<D3D12_RESOURCE_STATES> finalState, std::uint64_t serial)
{
    std::vector<D3D12_RESOURCE_BARRIER> barriers;

    for(DeferredBufferUpload& upload : batch.uploads)
    {
        // A fresh COMMON buffer is promoted to COPY_DEST by its copy.
        TextureMemoryAllocator::RecordActivation(commandList, upload.destination, D3D12_RESOURCE_STATE_COMMON);
        commandList->CopyBufferRegion(upload.destination, upload.destinationOffset, upload.staging.Get(), upload.stagingOffset,
            upload.size);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = upload.destination;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = finalState.value_or(upload.finalState);
        barriers.push_back(barrier);

        if(m_retiredStaging.empty() || m_retiredStaging.back().buffer != upload.staging)
        {
            m_retiredStaging.push_back({upload.staging, serial});
        }
    }

    if(!barriers.empty())
    {
        commandList->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
    }

    batch = {};
}

unsigned int DisplacementPass::EnsureRecords(Mesh& mesh, ID3D12GraphicsCommandList* commandList, ID3D12Device* device,
    ResourceUploader& uploader, DescriptorHeap& heap, const float* scale, std::uint64_t serial)
{
    DeferredBufferUploadBatch batch;
    uploader.SetDeferredBufferBatch(&batch);
    const unsigned int index = mesh.EnsureDisplacementRecords(device, uploader, heap, scale);
    uploader.SetDeferredBufferBatch(nullptr);

    // A failed creation has released its buffer: nothing to fill.
    if(index != UINT_MAX)
    {
        RecordUploads(commandList, batch, std::nullopt, serial);
    }

    return index;
}

void DisplacementPass::CollectRetired(std::uint64_t serial)
{
    std::erase_if(m_retiredStaging, [&](const RetiredStaging& retired) { return serial >= retired.serial + 4; });

    // Kept until the frames that may read them have completed (as GeometryCulling's).
    for(std::size_t index = 0; index < m_retired.size();)
    {
        if(serial >= m_retired[index].serial + 4)
        {
            m_retired[index].buffer.Shutdown();
            ReleasePyramid(m_retired[index].pyramid);
            m_retired.erase(m_retired.begin() + static_cast<std::ptrdiff_t>(index));
        }
        else
        {
            ++index;
        }
    }
}

void DisplacementPass::RetireBuffers(SelectionBuffers& buffers, std::uint64_t serial)
{
    for(Buffer* buffer : {&buffers.draws, &buffers.counters, &buffers.arguments, &buffers.oddArguments, &buffers.nodes[0],
        &buffers.nodes[1], &buffers.leaves, &buffers.flats, &buffers.order, &buffers.corners})
    {
        RetireBuffer(*buffer, serial);
    }

    buffers.drawCapacity = 0;
    buffers.cornerCapacity = 0;
}

bool DisplacementPass::EnsureBuffers(SelectionBuffers& buffers, ID3D12Device* device, DescriptorHeap& heap,
    std::uint32_t drawCount, std::uint64_t cornerEntries, std::uint64_t serial)
{
    const auto create = [&](Buffer& buffer, std::size_t bytes, bool srv)
    {
        RetireBuffer(buffer, serial);
        return buffer.InitializeGPUWritable(device, bytes) && buffer.CreateRawUAV(device, heap) &&
            (!srv || buffer.CreateRawSRV(device, heap));
    };

    bool created = true;

    if(!buffers.nodes[0].GetResource() || buffers.wantedNodeCapacity > buffers.nodeCapacity)
    {
        buffers.nodeCapacity = (std::max)(buffers.nodeCapacity, buffers.wantedNodeCapacity);
        created = created && create(buffers.nodes[0], std::size_t(buffers.nodeCapacity) * NodeBytes, false) &&
            create(buffers.nodes[1], std::size_t(buffers.nodeCapacity) * NodeBytes, false);
    }

    const bool leavesGrow = !buffers.leaves.GetResource() || buffers.wantedLeafCapacity > buffers.leafCapacity ||
        buffers.wantedFlatCapacity > buffers.flatCapacity;

    if(leavesGrow)
    {
        buffers.leafCapacity = (std::max)(buffers.leafCapacity, buffers.wantedLeafCapacity);
        buffers.flatCapacity = (std::max)(buffers.flatCapacity, buffers.wantedFlatCapacity);
        created = created && create(buffers.leaves, std::size_t(buffers.leafCapacity) * NodeBytes, true) &&
            create(buffers.flats, std::size_t(buffers.flatCapacity) * NodeBytes, true) &&
            create(buffers.order, (std::size_t(buffers.leafCapacity) + buffers.flatCapacity) * sizeof(std::uint32_t), true);
    }

    if(!buffers.counters.GetResource() || drawCount > buffers.drawCapacity)
    {
        buffers.drawCapacity = MaximumDraws;
        const std::size_t counterBytes = (CounterDraws + std::size_t(buffers.drawCapacity) * CounterDrawStride) * sizeof(std::uint32_t);
        created = created && create(buffers.counters, counterBytes, true);
        RetireBuffer(buffers.draws, serial);
        created = created && buffers.draws.InitializeGPUWritable(device, std::size_t(buffers.drawCapacity) * sizeof(DrawRecord)) &&
            buffers.draws.CreateStructuredSRV(device, heap, sizeof(DrawRecord));
    }

    if(!buffers.arguments.GetResource() || !buffers.oddArguments.GetResource())
    {
        created = created && create(buffers.arguments, ArgumentBytes, false) &&
            create(buffers.oddArguments, ArgumentBytes, false);
    }

    if(!buffers.corners.GetResource() || cornerEntries > buffers.cornerCapacity)
    {
        buffers.cornerCapacity = std::bit_ceil((std::max)(cornerEntries, std::uint64_t{65536}));
        // DisplacementCornerWords (DisplacementCommon.hlsli) uints per welded vertex.
        created = created && create(buffers.corners, buffers.cornerCapacity * CornerEntryBytes, true);
    }

    if(!created)
    {
        Log::Error("Close-range displacement: buffers could not be allocated.");
    }

    return created;
}

const DisplacementPass::Pyramid* DisplacementPass::EnsurePyramid(ID3D12GraphicsCommandList* commandList, ID3D12Device* device,
    UploadBuffer& upload, DescriptorHeap& heap, Texture& source, std::uint64_t serial)
{
    ID3D12Resource* const sourceResource = source.GetResource();

    if(!sourceResource || source.GetDescriptorIndex() == UINT_MAX)
    {
        return nullptr;
    }

    for(Pyramid& pyramid : m_pyramids)
    {
        if(pyramid.source == &source && pyramid.sourceResource == sourceResource)
        {
            pyramid.lastUsedSerial = serial;
            return &pyramid;
        }
    }

    const D3D12_RESOURCE_DESC sourceDescription = sourceResource->GetDesc();
    const auto width = static_cast<std::uint32_t>(sourceDescription.Width);
    const std::uint32_t height = sourceDescription.Height;
    const bool sixteen = SixteenBitHeights(sourceDescription.Format);
    // Level 0: ceil(size / 4) rounded up to powers of two, so the levels form an ordinary mip chain.
    const std::uint32_t levelWidth = std::bit_ceil((std::max)((width + 3) / 4, 1u));
    const std::uint32_t levelHeight = std::bit_ceil((std::max)((height + 3) / 4, 1u));
    const std::uint32_t levelCount = static_cast<std::uint32_t>(std::bit_width((std::max)(levelWidth, levelHeight)));

    Pyramid pyramid;
    pyramid.source = &source;
    pyramid.sourceResource = sourceResource;
    pyramid.width = width;
    pyramid.height = height;
    pyramid.levelCount = levelCount;
    pyramid.sourceSRV = source.GetDescriptorIndex();
    pyramid.sourceLevelCount = (std::max)(static_cast<std::uint32_t>(sourceDescription.MipLevels), 1u);
    pyramid.lastUsedSerial = serial;

    const DXGI_FORMAT format = sixteen ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = levelWidth;
    description.Height = levelHeight;
    description.DepthOrArraySize = 1;
    description.MipLevels = static_cast<UINT16>(levelCount);
    description.Format = format;
    description.SampleDesc.Count = 1;
    description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if(FAILED(device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &description,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&pyramid.resource))))
    {
        Log::Error("Close-range displacement: a height pyramid could not be allocated.");
        return nullptr;
    }

    pyramid.resource->SetName(L"Displacement height pyramid");

    if(!heap.CanAllocate(1 + 2 * std::size_t(levelCount)))
    {
        return nullptr;
    }

    pyramid.srv = heap.Allocate();
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = format;
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Texture2D.MipLevels = levelCount;
    device->CreateShaderResourceView(pyramid.resource.Get(), &view, heap.GetCPUHandle(pyramid.srv));

    for(std::uint32_t level = 0; level < levelCount; ++level)
    {
        const unsigned int levelSRV = heap.Allocate();
        view.Texture2D.MostDetailedMip = level;
        view.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(pyramid.resource.Get(), &view, heap.GetCPUHandle(levelSRV));
        pyramid.levelSRVs.push_back(levelSRV);

        const unsigned int levelUAV = heap.Allocate();
        D3D12_UNORDERED_ACCESS_VIEW_DESC access{};
        access.Format = format;
        access.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        access.Texture2D.MipSlice = level;
        device->CreateUnorderedAccessView(pyramid.resource.Get(), nullptr, &access, heap.GetCPUHandle(levelUAV));
        pyramid.levelUAVs.push_back(levelUAV);
    }

    // Built once: level 0 from the height texture as the GPU decodes it, then each level from the one below.
    std::uint32_t sourceWidth = width;
    std::uint32_t sourceHeight = height;

    for(std::uint32_t level = 0; level < levelCount; ++level)
    {
        const std::uint32_t targetWidth = (std::max)(levelWidth >> level, 1u);
        const std::uint32_t targetHeight = (std::max)(levelHeight >> level, 1u);
        PyramidConstants constants{};
        constants.sourceIndex = level == 0 ? source.GetDescriptorIndex() : pyramid.levelSRVs[level - 1];
        constants.targetIndex = pyramid.levelUAVs[level];
        constants.targetWidth = targetWidth;
        constants.targetHeight = targetHeight;
        constants.sourceWidth = sourceWidth;
        constants.sourceHeight = sourceHeight;
        constants.quantizationSteps = sixteen ? 65535.0f : 255.0f;
        const D3D12_GPU_VIRTUAL_ADDRESS address = upload.Allocate(&constants, sizeof(constants),
            D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

        if(address == 0)
        {
            ReleasePyramid(pyramid);
            return nullptr;
        }

        const ComputePipeline& pipeline = level == 0 ? m_pyramidFirst : m_pyramidNext;
        pipeline.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, address);
        commandList->Dispatch((targetWidth + 7) / 8, (targetHeight + 7) / 8, 1);
        Barrier(commandList, pyramid.resource.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, level);
        sourceWidth = targetWidth;
        sourceHeight = targetHeight;
    }

    m_pyramids.push_back(std::move(pyramid));
    return &m_pyramids.back();
}

void DisplacementPass::ReadStatistics(unsigned int frameSlot)
{
    if(!m_initialized || frameSlot >= ReadbackSlots)
    {
        return;
    }

    // A frame without displaced draws reads as none (the guard keeps its state).
    if(!m_pending[frameSlot].valid)
    {
        const float edge = m_statistics.smallestEdgePixels;
        const float range = m_statistics.geometryRangePixels;
        m_statistics = {};
        m_statistics.smallestEdgePixels = edge;
        m_statistics.geometryRangePixels = range;
        return;
    }

    Statistics statistics{};
    statistics.valid = true;
    statistics.frameSerial = m_pending[frameSlot].frameSerial;
    statistics.draws = m_pending[frameSlot].draws;
    statistics.baseTriangles = m_pending[frameSlot].baseTriangles;
    void* mapped = nullptr;
    const D3D12_RANGE range{0, ReadbackWords * sizeof(std::uint32_t)};
    const D3D12_RANGE noWrites{0, 0};

    if(SUCCEEDED(m_readback[frameSlot]->Map(0, &range, &mapped)))
    {
        const auto* counters = static_cast<const std::uint32_t*>(mapped);
        statistics.patches = counters[CounterLeaves];
        statistics.flats = counters[CounterFlats];
        statistics.droppedNodes = counters[CounterDroppedNodes];
        statistics.droppedPatches = counters[CounterDroppedLeaves];
        statistics.droppedFlats = counters[CounterDroppedFlats];
        statistics.deepestNode = counters[CounterDeepest];
        statistics.culledTriangles = counters[CounterCulledTriangles];
        m_readback[frameSlot]->Unmap(0, &noWrites);
    }

    const D3D12_RANGE timestampRange{frameSlot * StampsPerSlot * sizeof(std::uint64_t),
        (frameSlot + 1) * StampsPerSlot * sizeof(std::uint64_t)};

    if(m_timestampFrequency != 0 && SUCCEEDED(m_timestampReadback->Map(0, &timestampRange, &mapped)))
    {
        const auto* stamps = static_cast<const std::uint64_t*>(mapped) + frameSlot * StampsPerSlot;
        const double toMilliseconds = 1000.0 / static_cast<double>(m_timestampFrequency);

        if(stamps[2] > stamps[0] && stamps[1] >= stamps[0])
        {
            statistics.gpuMilliseconds = static_cast<double>(stamps[2] - stamps[0]) * toMilliseconds;
            statistics.selectionMilliseconds = static_cast<double>(stamps[1] - stamps[0]) * toMilliseconds;
        }

        m_timestampReadback->Unmap(0, &noWrites);
    }

    // Lists that overflowed grow for the next frame (their counts include the dropped records).
    const auto grow = [](std::uint32_t wanted, std::uint32_t count)
    {
        return count > wanted ? std::bit_ceil(count + count / 4) : wanted;
    };

    m_frame.wantedLeafCapacity = grow(m_frame.leafCapacity, statistics.patches);
    m_frame.wantedFlatCapacity = grow(m_frame.flatCapacity, statistics.flats);
    m_frame.wantedNodeCapacity = statistics.droppedNodes > 0 ? std::bit_ceil(m_frame.nodeCapacity * 2) : m_frame.nodeCapacity;
    statistics.patches = (std::min)(statistics.patches, m_frame.leafCapacity);
    statistics.flats = (std::min)(statistics.flats, m_frame.flatCapacity);
    statistics.triangles = std::uint64_t(statistics.patches) * 64 + statistics.flats;
    m_pending[frameSlot].valid = false;
    m_statistics = statistics;
    m_statisticsViewHash = m_pending[frameSlot].viewHash;
    UpdateQualityGuard();
    m_statistics.smallestEdgePixels = m_settings.smallestEdgePixels * m_guardScale;
    m_statistics.geometryRangePixels = m_settings.geometryRangePixels * m_guardRangeScale;
}

// --- Ray tracing meshes (§5.10) -------------------------------------------------------------------------------------------

namespace
{
    // DisplacementBuild.hlsl's constants.
    struct BuildConstants
    {
        float fieldCamera[4];
        float fieldLimits[4];
        std::uint32_t drawBufferIndex;
        std::uint32_t leafBufferIndex;
        std::uint32_t flatBufferIndex;
        std::uint32_t baseVertexBufferIndex;
        std::uint32_t vertexBufferIndex;
        std::uint32_t recordIndexBufferIndex;
        std::uint32_t structureIndexBufferIndex;
        std::uint32_t slotBufferIndex;
        std::uint32_t baseVertexCount;
        std::uint32_t baseTriangleCount;
        std::uint32_t leafCount;
        std::uint32_t flatCount;
        std::uint32_t drawSlots[16];
        std::uint32_t cornerBufferIndex;
        std::uint32_t padding[3];
    };
    static_assert(sizeof(BuildConstants) == 160);

    constexpr std::uint32_t PatchVertices = 45;
    constexpr std::uint32_t PatchTriangles = 64;
    // A build's step waits until the frame that recorded the previous one has completed.
    constexpr std::uint64_t BuildFrameDelay = 4;
    // Unused this many frames: the mesh is released (as the level BLAS cache's).
    constexpr std::uint64_t UnusedRayMeshFrames = 600;
    // Coarsening steps before a build gives up (the mesh is traced as its base mesh, with parallax mapping at hits).
    constexpr std::uint32_t MaximumAttempts = 8;
    // A mesh whose cap or budget would coarsen its finest edge past this many times the setting's is traced as its base
    // mesh instead: at that spacing the relief (centimetres) no longer shows, and the triangles would only take budget
    // from meshes it does show on (a large stretched cube, such as a road or a ground slab, at real scale).
    constexpr float MaximumEdgeCoarsening = 4.0f;
    // Compacted BLAS bytes per triangle (an estimate for the budget).
    constexpr std::uint64_t StructureBytesPerTriangle = 64;

    std::uint64_t HashCombine(std::uint64_t hash, std::uint64_t value)
    {
        hash ^= value + 0x9E3779B97F4A7C15ull + (hash << 6) + (hash >> 2);
        return hash;
    }

    std::uint64_t HashFloat(float value)
    {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    }

    std::uint64_t RayMeshKey(const DisplacementPass::RayMeshRequest& request)
    {
        std::uint64_t hash = HashCombine(0, reinterpret_cast<std::uintptr_t>(request.mesh));
        hash = HashCombine(hash, request.mesh->GetVertexCount());
        hash = HashCombine(hash, request.mesh->GetIndexCount());

        if(request.scaled)
        {
            for(float value : request.scale)
            {
                hash = HashCombine(hash, HashFloat(value));
            }
        }

        for(const DisplacementPass::RaySubmesh& submesh : request.submeshes)
        {
            hash = HashCombine(hash, submesh.firstTriangle);
            hash = HashCombine(hash, submesh.triangleCount);
            hash = HashCombine(hash, submesh.slot);
            hash = HashCombine(hash, reinterpret_cast<std::uintptr_t>(submesh.heightTexture));
            hash = HashCombine(hash, submesh.heightTexture ? reinterpret_cast<std::uintptr_t>(submesh.heightTexture->GetResource()) : 0);
            hash = HashCombine(hash, HashFloat(submesh.heightScale));
            hash = HashCombine(hash, HashFloat(submesh.heightBias));
            hash = HashCombine(hash, HashFloat(submesh.geometry.rayDetail));
            hash = HashCombine(hash, FadeFlags(submesh.geometry));

            for(float value : submesh.uvTransform)
            {
                hash = HashCombine(hash, HashFloat(value));
            }

            hash = HashCombine(hash, submesh.twoSided ? 1u : 0u);
        }

        return hash;
    }
}


bool DisplacementPass::ReferencesMesh(const Mesh* mesh) const
{
    for(const auto& [key, entry] : m_rayMeshes)
    {
        if(entry && entry->request.mesh == mesh)
        {
            return true;
        }
    }

    return false;
}

bool DisplacementPass::ReferencesTexture(const Texture* texture) const
{
    for(const Pyramid& pyramid : m_pyramids)
    {
        if(pyramid.source == texture)
        {
            return true;
        }
    }

    for(const auto& [key, entry] : m_rayMeshes)
    {
        for(const RaySubmesh& submesh : entry ? entry->request.submeshes : std::vector<RaySubmesh>{})
        {
            if(submesh.heightTexture == texture)
            {
                return true;
            }
        }
    }

    return false;
}

const Mesh* DisplacementPass::RequestRayTracingMesh(const RayMeshRequest& request, std::uint64_t frameSerial)
{
    if(!m_initialized || !request.mesh || request.submeshes.empty() || request.submeshes.size() > MaximumRaySubmeshes)
    {
        return nullptr;
    }

    const std::uint64_t key = RayMeshKey(request);
    auto found = m_rayMeshes.find(key);

    if(found == m_rayMeshes.end())
    {
        auto entry = std::make_unique<RayMesh>();
        entry->request = request;
        entry->edge = m_raySettings.finestEdge;
        found = m_rayMeshes.emplace(key, std::move(entry)).first;
    }

    RayMesh& entry = *found->second;
    entry.lastUsedSerial = frameSerial;
    return entry.state == RayMesh::State::Ready ? entry.mesh.get() : nullptr;
}

void DisplacementPass::RecordRayTracingBuilds(ID3D12GraphicsCommandList* commandList, ID3D12Device* device,
    ResourceUploader& uploader, UploadBuffer& upload, DescriptorHeap& heap, std::uint64_t frameSerial)
{
    if(!m_initialized || !commandList)
    {
        return;
    }

    CollectRetired(frameSerial);
    std::erase_if(m_retiredRayMeshes, [&](RetiredRayMesh& retired)
    {
        if(frameSerial < retired.serial + BuildFrameDelay)
        {
            return false;
        }

        retired.mesh->Shutdown();
        return true;
    });

    RayTracingStatistics statistics{};
    bool selected = false;
    bool emitted = false;
    bool heapsBound = false;
    const auto bindHeaps = [&]
    {
        if(!heapsBound)
        {
            ID3D12DescriptorHeap* heaps[] = {heap.GetHeap()};
            commandList->SetDescriptorHeaps(1, heaps);
            heapsBound = true;
        }
    };

    for(auto entry = m_rayMeshes.begin(); entry != m_rayMeshes.end();)
    {
        RayMesh& mesh = *entry->second;

        // Unused (the object went, the material changed): released once no frame in flight reads it.
        if(mesh.lastUsedSerial + UnusedRayMeshFrames < frameSerial)
        {
            RetireBuffers(mesh.buffers, frameSerial);

            if(mesh.mesh)
            {
                m_retiredRayMeshes.push_back({std::move(mesh.mesh), frameSerial});
            }

            entry = m_rayMeshes.erase(entry);
            continue;
        }

        if(mesh.state == RayMesh::State::Queued && !selected)
        {
            bindHeaps();
            selected = true;

            if(!StartRaySelection(mesh, commandList, device, uploader, upload, heap, frameSerial))
            {
                mesh.state = RayMesh::State::Failed;
                Log::Warning("Close-range displacement: a ray tracing mesh could not be built; it is traced as its base mesh.");
            }
        }
        else if(mesh.state == RayMesh::State::Selecting && frameSerial >= mesh.stepSerial + BuildFrameDelay && !emitted)
        {
            bindHeaps();
            emitted = true;

            if(!EmitRayMesh(mesh, commandList, device, uploader, upload, heap, frameSerial) &&
                mesh.state != RayMesh::State::Queued)
            {
                mesh.state = RayMesh::State::Failed;
                RetireBuffers(mesh.buffers, frameSerial);
                mesh.readback.Reset();

                if(!mesh.tooCoarse)
                {
                    Log::Warning(
                        "Close-range displacement: a ray tracing mesh could not be built; it is traced as its base mesh.");
                }
            }
        }

        if(mesh.state == RayMesh::State::Ready)
        {
            ++statistics.meshes;
            statistics.triangles += mesh.triangles;
            statistics.bytes += mesh.bytes;
        }
        else if(mesh.state != RayMesh::State::Failed)
        {
            ++statistics.building;
        }

        ++entry;
    }

    m_rayStatistics = statistics;
}

bool DisplacementPass::StartRaySelection(RayMesh& entry, ID3D12GraphicsCommandList* commandList, ID3D12Device* device,
    ResourceUploader& uploader, UploadBuffer& upload, DescriptorHeap& heap, std::uint64_t serial)
{
    Mesh& mesh = *entry.request.mesh;
    const unsigned int triangleBuffer = EnsureRecords(mesh, commandList, device, uploader, heap,
        entry.request.scaled ? entry.request.scale : nullptr, serial);

    if(triangleBuffer == UINT_MAX || mesh.GetVertexStride() != 28)
    {
        return false;
    }

    std::vector<DrawRecord> records;
    std::uint32_t initThreads = 0;
    std::uint64_t cornerEntries = 0;
    std::uint32_t depthLimit = 0;
    entry.pyramids.clear();

    for(const RaySubmesh& submesh : entry.request.submeshes)
    {
        const Pyramid* pyramid = submesh.heightTexture ?
            EnsurePyramid(commandList, device, upload, heap, *submesh.heightTexture, serial) : nullptr;

        if(!pyramid || submesh.triangleCount == 0 ||
            std::uint64_t(initThreads + submesh.triangleCount) * 3 > std::uint64_t(65535) * SelectGroupSize)
        {
            return false;
        }

        DrawRecord record{};
        // The instance's scale (the identity as authored): the field's lengths are world lengths on that instance, while
        // the emitted vertices stay in object space.
        record.transform[0] = record.previousTransform[0] = entry.request.scale[0];
        record.transform[5] = record.previousTransform[5] = entry.request.scale[1];
        record.transform[10] = record.previousTransform[10] = entry.request.scale[2];
        record.heightScale = submesh.heightScale;
        record.heightBias = submesh.heightBias;
        record.uvScale[0] = submesh.uvTransform[0];
        record.uvScale[1] = submesh.uvTransform[1];
        record.uvOffset[0] = submesh.uvTransform[2];
        record.uvOffset[1] = submesh.uvTransform[3];
        record.heightWidth = pyramid->width;
        record.heightHeight = pyramid->height;
        record.pyramidIndex = pyramid->srv;
        record.pyramidLevelCount = pyramid->levelCount;
        record.heightTextureIndex = pyramid->sourceSRV;
        record.heightLevelCount = pyramid->sourceLevelCount;
        record.surfaceFlags = FadeFlags(submesh.geometry) | (submesh.twoSided ? TwoSided : 0u);
        // Every point is geometry in a static field (the gate is 1) and the mesh never morphs on screen: a sharp ramp.
        record.gateHeight = std::abs(submesh.heightScale);
        record.edgeScale = Reciprocal(submesh.geometry.rayDetail, 1.0f);
        record.morphSlope = 1.0f;
        record.triangleBufferIndex = triangleBuffer;
        record.cornerBase = static_cast<std::uint32_t>(cornerEntries);
        record.firstTriangle = submesh.firstTriangle;
        record.triangleCount = submesh.triangleCount;
        record.firstInitThread = initThreads;
        records.push_back(record);
        entry.pyramids.push_back(pyramid->srv);
        initThreads += submesh.triangleCount;
        cornerEntries += mesh.GetVertexCount();
        depthLimit = (std::max)(depthLimit, DepthLimit(mesh.GetDisplacementMaxUVExtent(), record.uvScale[0],
            record.uvScale[1], record.heightWidth, record.heightHeight));
    }

    if(!EnsureBuffers(entry.buffers, device, heap, static_cast<std::uint32_t>(records.size()), cornerEntries, serial))
    {
        return false;
    }

    if(!entry.readback)
    {
        D3D12_HEAP_PROPERTIES readbackHeap{};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.Width = ReadbackWords * sizeof(std::uint32_t);
        description.Height = 1;
        description.DepthOrArraySize = 1;
        description.MipLevels = 1;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        if(FAILED(device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &description,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&entry.readback))))
        {
            return false;
        }
    }

    SelectConstants select{};
    select.fieldLimits[0] = entry.edge;
    select.fieldLimits[1] = m_settings.geometryRangePixels;
    select.fieldLimits[2] = m_settings.errorShare > 0.0f ? m_raySettings.errorTolerance : 0.0f;
    std::memcpy(select.previousFieldCamera, select.fieldCamera, sizeof(select.fieldCamera));
    std::memcpy(select.previousFieldLimits, select.fieldLimits, sizeof(select.fieldLimits));

    // Every plane accepts everything; no Hi-Z.
    for(auto& plane : select.frustumPlanes)
    {
        plane[3] = 1.0f;
    }

    const std::uint32_t splitPasses = depthLimit >= 4 ? (std::min)(depthLimit - 3, MaximumTreeDepth) : 0u;

    if(!RecordSelection(commandList, upload, entry.buffers, records, select, initThreads, splitPasses, entry.readback.Get(),
        ReadbackWords, true))
    {
        return false;
    }

    entry.state = RayMesh::State::Selecting;
    entry.stepSerial = serial;
    return true;
}

bool DisplacementPass::EmitRayMesh(RayMesh& entry, ID3D12GraphicsCommandList* commandList, ID3D12Device* device,
    ResourceUploader& uploader, UploadBuffer& upload, DescriptorHeap& heap, std::uint64_t serial)
{
    Mesh& source = *entry.request.mesh;
    std::uint32_t counters[ReadbackWords] = {};
    void* mapped = nullptr;
    const D3D12_RANGE range{0, ReadbackWords * sizeof(std::uint32_t)};
    const D3D12_RANGE noWrites{0, 0};

    if(FAILED(entry.readback->Map(0, &range, &mapped)))
    {
        return false;
    }

    std::memcpy(counters, mapped, sizeof(counters));
    entry.readback->Unmap(0, &noWrites);

    const auto requeue = [&]
    {
        entry.state = RayMesh::State::Queued;
        return false;
    };

    if(++entry.attempts > MaximumAttempts)
    {
        return false;
    }

    // Lists that overflowed grow; the selection runs again. Unless the leaves reached already pass the cap (the counts
    // are lower bounds then): the edge coarsens below instead, so a huge mesh does not spend its attempts growing lists.
    const bool overflowed =
        counters[CounterDroppedNodes] > 0 || counters[CounterDroppedLeaves] > 0 || counters[CounterDroppedFlats] > 0;
    const bool reachedCap =
        std::uint64_t(counters[CounterLeaves]) * PatchTriangles + counters[CounterFlats] > m_raySettings.triangleCap;

    if(overflowed && !reachedCap)
    {
        const auto grow = [](std::uint32_t capacity, std::uint32_t count)
        {
            return count > capacity ? std::bit_ceil(count + count / 4) : capacity;
        };

        entry.buffers.wantedLeafCapacity = grow(entry.buffers.leafCapacity, counters[CounterLeaves]);
        entry.buffers.wantedFlatCapacity = grow(entry.buffers.flatCapacity, counters[CounterFlats]);
        entry.buffers.wantedNodeCapacity = counters[CounterDroppedNodes] > 0 ? std::bit_ceil(entry.buffers.nodeCapacity * 2) :
            entry.buffers.nodeCapacity;
        return requeue();
    }

    const std::uint32_t leaves = counters[CounterLeaves];
    const std::uint32_t flats = counters[CounterFlats];
    const std::uint64_t baseTriangles = source.GetIndexCount() / 3;
    const std::uint64_t triangles = baseTriangles + std::uint64_t(leaves) * PatchTriangles + flats;
    const std::uint64_t vertices = source.GetVertexCount() + std::uint64_t(leaves) * PatchVertices + std::uint64_t(flats) * 3;
    const std::uint64_t bytes = vertices * 32 + triangles * (3 * 4 * 2 + 4) + triangles * StructureBytesPerTriangle;
    std::uint64_t others = 0;

    // Meshes in use (a replaced one waits out its unused frames uncounted).
    for(const auto& [key, other] : m_rayMeshes)
    {
        others += other.get() != &entry && other->state == RayMesh::State::Ready && other->lastUsedSerial + 8 >= serial ?
            other->bytes : 0;
    }

    // Over the cap (the displaced triangles; the base triangles they replace are degenerate in the BLAS) or the budget:
    // the edge coarsens (triangles go with its square).
    const double overCap = static_cast<double>(std::uint64_t(leaves) * PatchTriangles + flats) / m_raySettings.triangleCap;
    const double overBudget = static_cast<double>(others + bytes) / static_cast<double>(m_raySettings.budgetBytes);

    if(overCap > 1.0 || overBudget > 1.0)
    {
        const double ratio = (std::max)(overCap, overBudget);
        entry.edge *= static_cast<float>((std::max)(std::sqrt(ratio) * 1.05, 1.1));

        if(entry.edge > m_raySettings.finestEdge * MaximumEdgeCoarsening)
        {
            entry.tooCoarse = true;
            Log::Info("Close-range displacement: a ray tracing mesh of " + std::to_string(triangles) + " triangles is over " +
                (overCap > 1.0 ? "the per-mesh cap" : "the project budget") + " even at a " +
                std::to_string(m_raySettings.finestEdge * MaximumEdgeCoarsening * 1000.0f) +
                " mm finest edge; it is traced as its base mesh.");
            return false;
        }

        Log::Info("Close-range displacement: a ray tracing mesh of " + std::to_string(triangles) + " triangles is over " +
            (overCap > 1.0 ? "the per-mesh cap" : "the project budget") + "; its finest edge coarsens to " +
            std::to_string(entry.edge * 1000.0f) + " mm.");
        return requeue();
    }

    // The pyramids the selection read must still be the ones the emission reads.
    for(std::size_t index = 0; index < entry.request.submeshes.size(); ++index)
    {
        const Pyramid* pyramid = EnsurePyramid(commandList, device, upload, heap, *entry.request.submeshes[index].heightTexture,
            serial);

        if(!pyramid || pyramid->srv != entry.pyramids[index])
        {
            return requeue();
        }
    }

    // The base part (CPU): the base vertices with g = 0, the base triangles (degenerate in the acceleration structure's
    // index buffer where leaves replace them), the material slots.
    const MeshMetadata& metadata = source.GetMetadata();
    const auto baseVertexCount = static_cast<std::size_t>(source.GetVertexCount());
    const std::size_t baseIndexCount = static_cast<std::size_t>(baseTriangles) * 3;
    const auto* sourceVertices = source.GetDisplacementSourceVertices();
    const std::uint32_t* sourceIndices = source.GetDisplacementSourceIndices();

    if(!sourceVertices || !sourceIndices || source.GetDisplacementSourceVertexCount() != baseVertexCount ||
        source.GetDisplacementSourceIndexCount() != baseIndexCount)
    {
        return false;
    }

    const std::vector<PackedVertex> packed = PackVertices(std::span(sourceVertices, baseVertexCount));
    std::vector<std::uint32_t> vertexWords(baseVertexCount * 8, 0u);

    for(std::size_t vertex = 0; vertex < baseVertexCount; ++vertex)
    {
        std::memcpy(&vertexWords[vertex * 8], &packed[vertex], sizeof(PackedVertex));
    }

    std::vector<std::uint32_t> recordIndices(sourceIndices, sourceIndices + baseIndexCount);
    std::vector<std::uint32_t> structureIndices = recordIndices;
    std::vector<std::uint32_t> slots(static_cast<std::size_t>(baseTriangles), 0u);

    for(const MeshSubmesh& submesh : metadata.submeshes)
    {
        const std::size_t first = submesh.firstIndex / 3;
        const std::size_t last = (std::min)(first + submesh.indexCount / 3, slots.size());

        for(std::size_t triangle = first; triangle < last; ++triangle)
        {
            slots[triangle] = submesh.materialSlot;
        }
    }

    BuildConstants constants{};
    constants.fieldLimits[0] = entry.edge;
    constants.fieldLimits[1] = m_settings.geometryRangePixels;
    constants.fieldLimits[2] = m_settings.errorShare > 0.0f ? m_raySettings.errorTolerance : 0.0f;

    for(std::size_t index = 0; index < entry.request.submeshes.size(); ++index)
    {
        const RaySubmesh& submesh = entry.request.submeshes[index];
        constants.drawSlots[index] = submesh.slot;

        for(std::size_t triangle = submesh.firstTriangle;
            triangle < (std::min)(std::size_t(submesh.firstTriangle) + submesh.triangleCount, slots.size()); ++triangle)
        {
            const std::uint32_t corner = structureIndices[triangle * 3];
            structureIndices[triangle * 3 + 1] = corner;
            structureIndices[triangle * 3 + 2] = corner;
        }
    }

    Mesh::DisplacedRayTracingSeed seed;
    seed.vertexWords = vertexWords;
    seed.baseVertexCount = baseVertexCount;
    seed.vertexCount = static_cast<std::size_t>(vertices);
    seed.recordIndices = recordIndices;
    seed.structureIndices = structureIndices;
    seed.indexCount = static_cast<std::size_t>(triangles) * 3;
    seed.slots = slots;
    seed.bounds = source.GetBounds();

    // The relief's reach beyond the base mesh's bounds.
    float reach = 0.0f;

    for(const RaySubmesh& submesh : entry.request.submeshes)
    {
        reach = (std::max)(reach, std::abs(submesh.heightScale) + std::abs(submesh.heightBias));
    }

    seed.bounds.min = seed.bounds.min - Vector3(reach, reach, reach);
    seed.bounds.max = seed.bounds.max + Vector3(reach, reach, reach);

    auto built = std::make_unique<Mesh>();

    DeferredBufferUploadBatch uploads;
    uploads.stagingCapacity = seed.vertexWords.size_bytes() + seed.recordIndices.size_bytes() + seed.structureIndices.size_bytes() +
        seed.slots.size_bytes() + 64;
    uploader.SetDeferredBufferBatch(&uploads);
    const bool initialized = built->InitializeDisplacedRayTracing(device, uploader, heap, seed);
    uploader.SetDeferredBufferBatch(nullptr);

    if(!initialized)
    {
        return false;
    }

    const Mesh::DisplacedRayTracingTargets targets = built->GetDisplacedRayTracingTargets();
    constants.drawBufferIndex = entry.buffers.draws.GetDescriptorIndex();
    constants.leafBufferIndex = entry.buffers.leaves.GetDescriptorIndex();
    constants.flatBufferIndex = entry.buffers.flats.GetDescriptorIndex();
    constants.cornerBufferIndex = entry.buffers.corners.GetDescriptorIndex();
    constants.baseVertexBufferIndex = source.GetVertexBufferDescriptorIndex();
    constants.vertexBufferIndex = targets.vertices;
    constants.recordIndexBufferIndex = targets.recordIndices;
    constants.structureIndexBufferIndex = targets.structureIndices;
    constants.slotBufferIndex = targets.slots;
    constants.baseVertexCount = static_cast<std::uint32_t>(baseVertexCount);
    constants.baseTriangleCount = static_cast<std::uint32_t>(baseTriangles);
    constants.leafCount = leaves;
    constants.flatCount = flats;
    const D3D12_GPU_VIRTUAL_ADDRESS address = upload.Allocate(&constants, sizeof(constants),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(address == 0)
    {
        built->Shutdown();
        return false;
    }

    // The mesh tracks its seeded buffers from COMMON (Buffer::InitializeGPUWritableSeeded).
    RecordUploads(commandList, uploads, D3D12_RESOURCE_STATE_COMMON, serial);
    built->BeginDisplacedRayTracingWrites(commandList);

    if(leaves > 0)
    {
        m_buildEmitPatches.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, address);
        const std::uint32_t rows = (leaves + 65534) / 65535;
        commandList->Dispatch(rows > 1 ? 65535 : leaves, rows, 1);
    }

    if(flats > 0)
    {
        m_buildEmitFlats.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, address);
        commandList->Dispatch((flats + 63) / 64, 1, 1);
    }

    built->EndDisplacedRayTracingWrites(commandList);

    // The selection's lists are read above: released once this frame has completed.
    RetireBuffers(entry.buffers, serial);
    entry.readback.Reset();
    entry.leaves = leaves;
    entry.flats = flats;
    entry.triangles = triangles;
    entry.bytes = bytes;
    entry.mesh = std::move(built);
    entry.state = RayMesh::State::Ready;
    float rayDetail = 0.0f;

    for(const RaySubmesh& submesh : entry.request.submeshes)
    {
        rayDetail = (std::max)(rayDetail, submesh.geometry.rayDetail);
    }

    Log::Info("Close-range displacement: ray tracing mesh built: " + std::to_string(triangles) + " triangles (" +
        std::to_string(leaves) + " patches, " + std::to_string(flats) + " flats) for a " +
        std::to_string(entry.request.mesh->GetIndexCount() / 3) + "-triangle mesh, finest edge " +
        std::to_string(entry.edge * 1000.0f / (std::max)(rayDetail, 1.0e-3f)) + " mm, RT detail " + std::to_string(rayDetail) + ", " +
        std::to_string(bytes / (1024 * 1024)) + " MiB.");
    return true;
}

void DisplacementPass::UpdateQualityGuard()
{
    // Design §6.1: all displaced meshes coarsen together. The guard decides on the median cost of the last 8 frames (one
    // slow frame, such as a pyramid's first build or a scene switch, does not move it): over budget, a step coarser (T_px
    // up by GuardStep to 12 px at most, then A_geo); comfortably under it for 30 frames (below), a step back. After a step
    // it waits for 8 new frames. Every change moves geomorph weights, never topology at once, so it does not pop.
    //
    // A still view must keep its tessellation (2026-12-10: surfaces alternated between dense and sparse patches with the
    // camera at rest). The finer step's cost is a prediction, and a step finer can turn flat leaves into 64-triangle
    // patches and cost far more than predicted: the guard stepped finer, measured over budget, stepped back, waited 30
    // frames under budget and stepped finer again, a 38-frame loop of its own making, and noisy timings moved it near
    // the budget too. So, while nothing in the view changes (camera, draws, their transforms and relief):
    //   - a step measured over budget is not tried again (m_guardRejected) until the view changes;
    //   - coarsening needs the cost over the budget by GuardStaticMargin, not just over it (timing noise near the budget);
    // and in any view a step back needs the finer step predicted under 90% of the budget (hysteresis wider than the
    // step's predicted change) and 30 frames under it, while coarsening takes 8: slow recovery, quick relief. Moving the
    // camera clears the rejected steps, so detail comes back step by step as before.
    if(!m_settings.qualityGuard || m_statistics.draws == 0)
    {
        m_guardSamples = 0;
        m_framesUnder = 0;
        return;
    }

    constexpr double DrawMillisecondsPerTriangle = 1.3e-6;
    constexpr float GuardStep = 1.25f;
    constexpr double GuardStaticMargin = 1.15;
    // A_geo up to 8x: 1.25^10 = 9.3, capped.
    constexpr std::uint32_t MaximumRangeSteps = 10;

    // The steps: T_px first (to 12 px), then A_geo.
    const float maximumScale = 12.0f / (std::max)(m_settings.smallestEdgePixels, 1.0f);
    const auto edgeSteps = static_cast<std::uint32_t>((std::max)(0.0, std::ceil(std::log(double(maximumScale)) /
        std::log(double(GuardStep)) - 1.0e-6)));
    const std::uint32_t lastLevel = edgeSteps + MaximumRangeSteps;
    const auto applyLevel = [&]()
    {
        const std::uint32_t edgeLevel = (std::min)(m_guardLevel, edgeSteps);
        const std::uint32_t rangeLevel = m_guardLevel - edgeLevel;
        m_guardScale = (std::min)(static_cast<float>(std::pow(double(GuardStep), double(edgeLevel))), maximumScale);
        m_guardScale = (std::max)(m_guardScale, 1.0f);
        m_guardRangeScale = (std::min)(static_cast<float>(std::pow(double(GuardStep), double(rangeLevel))), 8.0f);
    };

    m_guardLevel = (std::min)(m_guardLevel, lastLevel);

    // A change of view lets the guard try every step again.
    const bool viewChanged = m_statisticsViewHash != m_guardViewHash;
    m_guardViewHash = m_statisticsViewHash;

    if(viewChanged)
    {
        m_guardRejected = 0;
        m_guardStillFrames = 0;
    }
    else if(m_guardStillFrames < UINT32_MAX)
    {
        ++m_guardStillFrames;
    }

    // The cost the budget covers (§6.1): selection, evaluation and the displaced share of the G-buffer pass, not the
    // residual parallax march of the displaced pixels (budgeted with POM, which it replaces). The pass's timestamps cannot
    // split the draws' pixel work, so the draws count by their triangles: 1.3 ns per drawn triangle for the mesh shader,
    // raster and G-buffer shading at 4 to 8 px edges, measured on an RTX 4080 with the residual march off (Floor and Wall
    // views; build/disp/review/optimisation). Timing the whole pass made grazing views, whose residual march alone exceeds
    // the budget, coarsen to the limit and then hand more pixels to the march.
    const double drawMilliseconds = static_cast<double>(m_statistics.triangles) * DrawMillisecondsPerTriangle;
    m_guardCosts[m_guardSamples % GuardWindow] = m_statistics.selectionMilliseconds + drawMilliseconds;
    m_guardDrawCosts[m_guardSamples % GuardWindow] = drawMilliseconds;

    if(++m_guardSamples < GuardWindow)
    {
        applyLevel();
        return;
    }

    std::array<double, GuardWindow> sorted = m_guardCosts;
    std::nth_element(sorted.begin(), sorted.begin() + GuardWindow / 2, sorted.end());
    const double cost = sorted[GuardWindow / 2];
    std::array<double, GuardWindow> sortedDraws = m_guardDrawCosts;
    std::nth_element(sortedDraws.begin(), sortedDraws.begin() + GuardWindow / 2, sortedDraws.end());
    // A step finer: the selection stays, the drawn triangles go with the square of the edge.
    const double finerCost = cost + sortedDraws[GuardWindow / 2] * (GuardStep * GuardStep - 1.0);
    const double budget = m_settings.budgetMilliseconds;
    // The view has not changed for a whole window: hold unless clearly over budget.
    const bool still = m_guardStillFrames >= GuardWindow;
    const double coarsenAbove = still ? budget * GuardStaticMargin : budget;
    const bool finerRejected = m_guardLevel > 0 && m_guardLevel - 1 < 64 &&
        (m_guardRejected & (std::uint64_t(1) << (m_guardLevel - 1))) != 0;

    if(cost > coarsenAbove && m_guardLevel < lastLevel)
    {
        if(m_guardLevel < 64)
        {
            m_guardRejected |= std::uint64_t(1) << m_guardLevel;
        }

        ++m_guardLevel;
        m_framesUnder = 0;
        m_guardSamples = 0;
    }
    else if(m_guardLevel > 0 && !finerRejected && finerCost < budget * 0.9)
    {
        if(++m_framesUnder >= 30)
        {
            --m_guardLevel;
            m_framesUnder = 0;
            m_guardSamples = 0;
        }
    }
    else
    {
        m_framesUnder = 0;
    }

    applyLevel();
}

// The selection for one set of buffers: uploads, corner heights, the patch trees, leaves in draw order, and the first
// `readbackWords` counters copied to `readback`. Leaves the leaf lists readable and the counters ready as arguments.
bool DisplacementPass::RecordSelection(ID3D12GraphicsCommandList* commandList, UploadBuffer& upload,
    SelectionBuffers& buffers, const std::vector<DrawRecord>& records, SelectConstants& select, std::uint32_t initThreads,
    std::uint32_t splitPasses, ID3D12Resource* readback, std::uint32_t readbackWords, bool staticField)
{
    const ComputePipeline& selectInit = staticField ? m_buildSelectInit : m_selectInit;
    const ComputePipeline& selectSplit = staticField ? m_buildSelectSplit : m_selectSplit;
    const auto drawCount = static_cast<std::uint32_t>(records.size());
    static_assert(sizeof(DrawRecord) == 192);
    static_assert(sizeof(SelectConstants) == 560);
    select.drawBufferIndex = buffers.draws.GetDescriptorIndex();
    select.drawCount = drawCount;
    select.initThreadCount = initThreads;
    select.nodeBufferIndex0 = buffers.nodes[0].GetUAVDescriptorIndex();
    select.nodeBufferIndex1 = buffers.nodes[1].GetUAVDescriptorIndex();
    select.leafBufferIndex = buffers.leaves.GetUAVDescriptorIndex();
    select.flatBufferIndex = buffers.flats.GetUAVDescriptorIndex();
    select.counterBufferIndex = buffers.counters.GetUAVDescriptorIndex();
    select.leafIndexBufferIndex = buffers.order.GetUAVDescriptorIndex();
    select.nodeCapacity = buffers.nodeCapacity;
    select.leafCapacity = buffers.leafCapacity;
    select.flatCapacity = buffers.flatCapacity;
    select.cornerBufferIndex = buffers.corners.GetUAVDescriptorIndex();
    select.argumentBufferIndex = buffers.arguments.GetUAVDescriptorIndex();
    select.oddArgumentBufferIndex = buffers.oddArguments.GetUAVDescriptorIndex();

    // Uploads: the draw records, a zeroed counter block, the split arguments' initial (0, 1, 1, 0), the constants.
    const std::size_t counterBytes = (CounterDraws + std::size_t(drawCount) * CounterDrawStride) * sizeof(std::uint32_t);
    const std::vector<std::uint32_t> zeros(counterBytes / sizeof(std::uint32_t), 0u);
    std::array<std::uint32_t, ArgumentBytes / sizeof(std::uint32_t)> initialArguments{};

    for(std::size_t slot = 0; slot < initialArguments.size() / 4; ++slot)
    {
        initialArguments[slot * 4 + 1] = 1;
        initialArguments[slot * 4 + 2] = 1;
    }

    UploadLocation recordLocation{};
    UploadLocation zeroLocation{};
    UploadLocation argumentLocation{};
    const D3D12_GPU_VIRTUAL_ADDRESS recordAddress = upload.Allocate(records.data(), records.size() * sizeof(DrawRecord), 16,
        recordLocation);
    const D3D12_GPU_VIRTUAL_ADDRESS zeroAddress = upload.Allocate(zeros.data(), counterBytes, 16, zeroLocation);
    const D3D12_GPU_VIRTUAL_ADDRESS argumentAddress = upload.Allocate(initialArguments.data(), ArgumentBytes, 16,
        argumentLocation);
    const D3D12_GPU_VIRTUAL_ADDRESS selectAddress = upload.Allocate(&select, sizeof(select),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(recordAddress == 0 || zeroAddress == 0 || argumentAddress == 0 || selectAddress == 0)
    {
        Log::Error("Close-range displacement: upload failed.");
        return false;
    }

    for(Buffer* buffer : {&buffers.draws, &buffers.counters, &buffers.arguments, &buffers.oddArguments})
    {
        buffer->Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    }

    commandList->CopyBufferRegion(buffers.draws.GetResource(), 0, recordLocation.resource, recordLocation.offset,
        records.size() * sizeof(DrawRecord));
    commandList->CopyBufferRegion(buffers.counters.GetResource(), 0, zeroLocation.resource, zeroLocation.offset, counterBytes);

    for(Buffer* buffer : {&buffers.arguments, &buffers.oddArguments})
    {
        commandList->CopyBufferRegion(buffer->GetResource(), 0, argumentLocation.resource, argumentLocation.offset,
            ArgumentBytes);
    }

    buffers.draws.Transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    for(Buffer* buffer : {&buffers.counters, &buffers.arguments, &buffers.oddArguments, &buffers.nodes[0], &buffers.nodes[1],
        &buffers.leaves, &buffers.flats, &buffers.order, &buffers.corners})
    {
        buffer->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    const auto bind = [&](const ComputePipeline& pipeline, std::uint32_t list, std::uint32_t depth)
    {
        pipeline.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, selectAddress);
        const std::uint32_t pass[4] = {list, depth, 0, 0};
        commandList->SetComputeRoot32BitConstants(1, 4, pass, 0);
    };
    const auto groups = [](std::uint64_t threads)
    {
        return static_cast<UINT>((threads + SelectGroupSize - 1) / SelectGroupSize);
    };

    // 1. Corner heights.
    bind(m_cornerClear, 0, 0);
    commandList->Dispatch(groups(std::uint64_t(initThreads) * 3), 1, 1);
    UavBarrier(commandList);
    bind(m_cornerHeights, 0, 0);
    commandList->Dispatch(groups(std::uint64_t(initThreads) * 3), 1, 1);
    UavBarrier(commandList);

    // 2. The patch trees: roots, then one split pass per depth.
    bind(selectInit, 0, 0);
    commandList->Dispatch(groups(initThreads), 1, 1);

    // One barrier batch per depth: the previous pass's writes, its arguments back to UAV, this pass's to indirect.
    const auto splitBarriers = [&](Buffer* toIndirect, Buffer* toUnordered)
    {
        D3D12_RESOURCE_BARRIER barriers[3]{};
        UINT count = 0;

        if(toUnordered && toUnordered->PrepareTransition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, barriers[count]))
        {
            ++count;
        }

        if(toIndirect && toIndirect->PrepareTransition(commandList, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, barriers[count]))
        {
            ++count;
        }

        barriers[count].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barriers[count].UAV.pResource = nullptr;
        commandList->ResourceBarrier(count + 1, barriers);
    };

    Buffer* previousArguments = nullptr;

    for(std::uint32_t depth = 0; depth < splitPasses; ++depth)
    {
        const std::uint32_t list = depth & 1u;
        Buffer& arguments = list == 0u ? buffers.arguments : buffers.oddArguments;

        splitBarriers(&arguments, previousArguments);
        bind(selectSplit, list, depth);
        commandList->ExecuteIndirect(m_dispatchSignature.Get(), 1, arguments.GetResource(), depth * 16, nullptr, 0);
        previousArguments = &arguments;
    }

    splitBarriers(nullptr, previousArguments);

    // 3. Leaves in draw order, and each draw's mesh shader arguments.
    bind(m_leafPrefix, 0, 0);
    commandList->Dispatch(1, 1, 1);
    UavBarrier(commandList);
    buffers.arguments.Transition(commandList, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    bind(m_leafScatter, 0, 0);
    commandList->ExecuteIndirect(m_dispatchSignature.Get(), 1, buffers.arguments.GetResource(), ScatterArgumentSlot * 16, nullptr, 0);
    UavBarrier(commandList);

    // Statistics: the global counters, read two frames later.
    buffers.counters.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);
    commandList->CopyBufferRegion(readback, 0, buffers.counters.GetResource(), 0, readbackWords * sizeof(std::uint32_t));
    buffers.counters.Transition(commandList, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    // The corner table too: the mesh shaders and the ray tracing build read its sectors (DisplacementCornerTable.hlsli).
    for(Buffer* buffer : {&buffers.leaves, &buffers.flats, &buffers.order, &buffers.corners})
    {
        buffer->Transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    return true;
}

void DisplacementPass::SetProjectQuality(float smallestEdgePixels, std::uint64_t rayTracingBudgetBytes)
{
    if(!m_edgeOverride && std::isfinite(smallestEdgePixels))
    {
        m_settings.smallestEdgePixels = std::clamp(smallestEdgePixels, 3.0f, 12.0f);
    }

    m_raySettings.budgetBytes = (std::max)(rayTracingBudgetBytes, std::uint64_t(16) << 20);
}

bool DisplacementPass::Record(ID3D12GraphicsCommandList* commandList, ID3D12Device* device, ResourceUploader& uploader,
    UploadBuffer& upload, DescriptorHeap& heap, std::vector<DrawRequest>& draws, const FrameInput& input)
{
    if(!m_initialized || draws.empty() || !commandList || input.renderHeight == 0)
    {
        return false;
    }

    CollectRetired(input.frameSerial);

    // Nearest first: draws past the limits are left in `draws` for the caller to draw with parallax mapping.
    std::stable_sort(draws.begin(), draws.end(), [](const DrawRequest& a, const DrawRequest& b)
    {
        return a.distanceSquared < b.distanceSquared;
    });

    const float smallestEdge = m_settings.smallestEdgePixels * m_guardScale;
    const float geometryRange = m_settings.geometryRangePixels * m_guardRangeScale;

    // Per draw: the mesh's records and the height texture's pyramid.
    std::vector<DrawRecord> records;
    std::vector<const DrawRequest*> accepted;
    records.reserve(draws.size());
    accepted.reserve(draws.size());
    std::uint32_t initThreads = 0;
    std::uint64_t cornerEntries = 0;
    std::uint32_t depthLimit = 0;

    for(const DrawRequest& draw : draws)
    {
        if(accepted.size() >= MaximumDraws || !draw.mesh || !draw.heightTexture || !draw.material || draw.triangleCount == 0)
        {
            continue;
        }

        // Selection dispatches are one-dimensional: at most 65535 groups of 64 threads, three per triangle.
        if(std::uint64_t(initThreads + draw.triangleCount) * 3 > std::uint64_t(65535) * SelectGroupSize)
        {
            continue;
        }

        // A scaled instance's records keep its relief in world metres (as parallax mapping measures it).
        float scale[3];
        const bool scaled = DisplacementMeshData::QuantisedInstanceScale(draw.model, scale);
        const unsigned int triangleBuffer = EnsureRecords(*draw.mesh, commandList, device, uploader, heap,
            scaled ? scale : nullptr, input.frameSerial);

        if(triangleBuffer == UINT_MAX)
        {
            continue;
        }

        const Pyramid* pyramid = EnsurePyramid(commandList, device, upload, heap, *draw.heightTexture, input.frameSerial);

        if(!pyramid)
        {
            continue;
        }

        const GPUMaterial& material = *draw.material;
        DrawRecord record{};

        for(int row = 0; row < 3; ++row)
        {
            for(int column = 0; column < 4; ++column)
            {
                record.transform[row * 4 + column] = draw.model.m[row][column];
                record.previousTransform[row * 4 + column] = draw.previousModel.m[row][column];
            }
        }

        record.heightScale = material.heightScale;
        record.heightBias = material.heightBias;
        record.uvScale[0] = material.uvTransform[0];
        record.uvScale[1] = material.uvTransform[1];
        record.uvOffset[0] = material.uvTransform[2];
        record.uvOffset[1] = material.uvTransform[3];
        record.heightWidth = pyramid->width;
        record.heightHeight = pyramid->height;
        record.pyramidIndex = pyramid->srv;
        record.pyramidLevelCount = pyramid->levelCount;
        record.heightTextureIndex = pyramid->sourceSRV;
        record.heightLevelCount = pyramid->sourceLevelCount;
        // Open edges stay on the base surface so the relief meets whatever lies beside the mesh; seams take both sides.
        record.surfaceFlags = FadeFlags(draw.geometry) | ((draw.variant & VariantTwoSided) != 0u ? TwoSided : 0u);
        record.gateHeight = std::abs(material.heightScale) * (std::max)(draw.geometry.geometryRange, 0.0f);
        // Never below 3 pixels (design §6.1), whatever the material asks.
        record.edgeScale = (std::max)(Reciprocal(draw.geometry.detail, 1.0f), 3.0f / (std::max)(smallestEdge, 3.0f));
        record.morphSlope = Reciprocal(draw.geometry.morphSmoothness, 1.0f);
        record.triangleBufferIndex = triangleBuffer;
        record.cornerBase = static_cast<std::uint32_t>(cornerEntries);
        record.firstTriangle = draw.firstTriangle;
        record.triangleCount = draw.triangleCount;
        record.firstInitThread = initThreads;
        records.push_back(record);
        accepted.push_back(&draw);
        initThreads += draw.triangleCount;
        cornerEntries += draw.mesh->GetVertexCount();
        depthLimit = (std::max)(depthLimit, DepthLimit(draw.mesh->GetDisplacementMaxUVExtent(), record.uvScale[0],
            record.uvScale[1], record.heightWidth, record.heightHeight));
    }

    if(records.empty() || !EnsureBuffers(m_frame, device, heap, static_cast<std::uint32_t>(records.size()), cornerEntries,
        input.frameSerial))
    {
        return false;
    }

    const auto drawCount = static_cast<std::uint32_t>(records.size());
    // Nodes at depth d split while d + 4 <= the depth limit: split passes over depths 0 .. limit - 4.
    const std::uint32_t splitPasses = depthLimit >= 4 ? (std::min)(depthLimit - 3, MaximumTreeDepth) : 0u;

    SelectConstants select{};
    // The error rule scales with T_px (the quality guard coarsens both).
    const float errorThreshold = smallestEdge * m_settings.errorShare;
    Field(input.view, input.unjitteredViewProjection, input.renderHeight, smallestEdge, geometryRange, errorThreshold,
        select.fieldCamera, select.fieldLimits);
    Field(input.previousView, input.previousViewProjection, input.renderHeight, smallestEdge, geometryRange, errorThreshold,
        select.previousFieldCamera, select.previousFieldLimits);

    {
        const Matrix4& m = input.unjitteredViewProjection;
        const auto plane = [&](int index, int row, float sign, bool add)
        {
            for(int column = 0; column < 4; ++column)
            {
                select.frustumPlanes[index][column] = add ? m.m[3][column] + sign * m.m[row][column] : m.m[row][column];
            }
        };

        plane(0, 0, 1.0f, true);
        plane(1, 0, -1.0f, true);
        plane(2, 1, 1.0f, true);
        plane(3, 1, -1.0f, true);
        plane(4, 2, 1.0f, false);
        plane(5, 2, -1.0f, true);
    }

    if(input.pyramid)
    {
        select.hizViewProjection = input.pyramid->viewProjection;
        select.hizIndex = input.pyramid->bufferIndex;
        select.hizLevelCount = input.pyramid->levelCount;
        select.hizSize[0] = input.pyramid->size[0];
        select.hizSize[1] = input.pyramid->size[1];
        std::memcpy(select.hizLevels, input.pyramid->levels, sizeof(select.hizLevels));
        select.hizValid = 1;
    }

    const unsigned int slot = input.frameSlot % ReadbackSlots;
    commandList->EndQuery(m_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * StampsPerSlot);

    if(!RecordSelection(commandList, upload, m_frame, records, select, initThreads, splitPasses, m_readback[slot].Get(),
        ReadbackWords, false))
    {
        return false;
    }

    MeshConstants mesh{};
    std::memcpy(mesh.fieldCamera, select.fieldCamera, sizeof(mesh.fieldCamera));
    std::memcpy(mesh.fieldLimits, select.fieldLimits, sizeof(mesh.fieldLimits));
    std::memcpy(mesh.previousFieldCamera, select.previousFieldCamera, sizeof(mesh.previousFieldCamera));
    std::memcpy(mesh.previousFieldLimits, select.previousFieldLimits, sizeof(mesh.previousFieldLimits));
    mesh.drawBufferIndex = m_frame.draws.GetDescriptorIndex();
    mesh.leafBufferIndex = m_frame.leaves.GetDescriptorIndex();
    mesh.flatBufferIndex = m_frame.flats.GetDescriptorIndex();
    mesh.counterBufferIndex = m_frame.counters.GetDescriptorIndex();
    mesh.leafIndexBufferIndex = m_frame.order.GetDescriptorIndex();
    mesh.cornerBufferIndex = m_frame.corners.GetDescriptorIndex();
    const D3D12_GPU_VIRTUAL_ADDRESS meshAddress = upload.Allocate(&mesh, sizeof(mesh),
        D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(meshAddress == 0)
    {
        Log::Error("Close-range displacement: upload failed.");
        return false;
    }

    // Selection done: the draws' share of the time starts here.
    commandList->EndQuery(m_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * StampsPerSlot + 1);

    // 4. The draws: patch leaves, then flat leaves, per draw.
    m_viewModeDraws.clear();
    m_viewModeMeshConstants = meshAddress;
    m_viewModeFrameSerial = input.frameSerial;

    for(std::uint32_t draw = 0; draw < drawCount; ++draw)
    {
        const DrawRequest& request = *accepted[draw];
        std::uint32_t constants[MaterialRootConstants + 1] = {};
        std::copy(std::begin(request.rootConstants), std::end(request.rootConstants), constants);
        constants[MaterialRootConstants] = draw;
        ViewModeDraw& kept = m_viewModeDraws.emplace_back();
        std::copy(std::begin(constants), std::end(constants), kept.constants);
        kept.objectConstants = request.objectConstants;
        kept.mirrored = request.mirrored;
        kept.variant = request.variant;

        for(unsigned int kind = 0; kind < 2; ++kind)
        {
            const Pipeline& pipeline = kind == 0 ? m_patchPipelines[request.variant] : m_flatPipelines[request.variant];
            pipeline.Bind(commandList, request.mirrored);
            commandList->SetGraphicsRoot32BitConstants(0, MaterialRootConstants + 1, constants, 0);
            commandList->SetGraphicsRootConstantBufferView(1, input.cameraConstants);
            commandList->SetGraphicsRootConstantBufferView(2, request.objectConstants);
            commandList->SetGraphicsRootConstantBufferView(3, meshAddress);
            const std::uint64_t offset = (CounterDraws + std::uint64_t(draw) * CounterDrawStride +
                (kind == 0 ? DrawPatchArguments : DrawFlatArguments)) * sizeof(std::uint32_t);
            commandList->ExecuteIndirect(m_dispatchMeshSignature.Get(), 1, m_frame.counters.GetResource(), offset, nullptr, 0);
        }
    }

    commandList->EndQuery(m_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * StampsPerSlot + 2);
    commandList->ResolveQueryData(m_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * StampsPerSlot, StampsPerSlot,
        m_timestampReadback.Get(), slot * StampsPerSlot * sizeof(std::uint64_t));

    m_pending[slot].valid = true;
    m_pending[slot].frameSerial = input.frameSerial;
    m_pending[slot].draws = drawCount;
    m_pending[slot].baseTriangles = initThreads;

    // The view the selection saw, without the guard's own T_px and A_geo (its steps must not read as a change of view).
    {
        std::uint64_t hash = HashCombine(0, drawCount);

        for(int component = 0; component < 4; ++component)
        {
            hash = HashCombine(hash, HashFloat(select.fieldCamera[component]));
        }

        for(const auto& plane : select.frustumPlanes)
        {
            for(const float value : plane)
            {
                hash = HashCombine(hash, HashFloat(value));
            }
        }

        for(const DrawRecord& record : records)
        {
            for(const float value : record.transform)
            {
                hash = HashCombine(hash, HashFloat(value));
            }

            hash = HashCombine(hash, HashFloat(record.heightScale));
            hash = HashCombine(hash, HashFloat(record.heightBias));
            hash = HashCombine(hash, record.triangleCount);
            hash = HashCombine(hash, record.triangleBufferIndex);
        }

        m_pending[slot].viewHash = hash;
    }

    // What was not accepted is left in `draws` for the caller's parallax path.
    std::vector<DrawRequest> rest;

    for(const DrawRequest& request : draws)
    {
        if(std::find(accepted.begin(), accepted.end(), &request) == accepted.end())
        {
            rest.push_back(request);
        }
    }

    draws = std::move(rest);
    return true;
}

// Editor view modes: the G-buffer draw's mesh shaders with the view mode's pixel shader (Triangle.hlsl, through the pixel
// shader file Initialize chose), one target (the display-encoded final image) or none (the depth prepass).
bool DisplacementPass::InitializeViewModePipelines(ID3D12Device* device, unsigned int mode, DXGI_FORMAT colorFormat,
    DXGI_FORMAT depthFormat)
{
    if(m_viewModePipelinesTried[mode])
    {
        return m_viewModePatchPipelines[mode][0].IsInitialized();
    }

    m_viewModePipelinesTried[mode] = true;

    if(!m_shaders || !m_meshFile || !m_pixelFile)
    {
        return false;
    }

    static constexpr const char* UnlitShaders[VariantCount] = {"PSUnlitParallax", "PSUnlitParallaxMasked",
        "PSUnlitParallaxTwoSided", "PSUnlitParallaxMaskedTwoSided"};
    bool created = true;

    for(unsigned int variant = 0; created && variant < VariantCount; ++variant)
    {
        const char* pixel = mode == 0 ? "PSViewModeDepth" : mode == 1 ? UnlitShaders[variant] :
            mode == 2 ? "PSWireframe" : "PSWireframeShaded";

        for(unsigned int kind = 0; created && kind < 2; ++kind)
        {
            PipelineDescription description{};
            description.sampler = MaterialSamplerDescription();
            description.meshShader = m_shaders->Load({m_meshFile, kind == 0 ? "MSPatch" : "MSFlat", ShaderStage::Mesh});
            description.additionalSamplers.push_back(PathTraceMaterialSampler(9));
            description.pixelShader = m_shaders->Load({m_pixelFile, pixel, ShaderStage::Pixel});
            description.rootParameters.push_back({RootParameterType::Constants, 0, MaterialRootConstants + 1,
                D3D12_SHADER_VISIBILITY_ALL});
            description.rootParameters.push_back({RootParameterType::ConstantBuffer, 1, 0, D3D12_SHADER_VISIBILITY_ALL});
            description.rootParameters.push_back({RootParameterType::ConstantBuffer, 2, 0, D3D12_SHADER_VISIBILITY_ALL});
            description.rootParameters.push_back({RootParameterType::ConstantBuffer, 4, 0, D3D12_SHADER_VISIBILITY_ALL});
            description.depthEnabled = true;
            description.depthFormat = depthFormat;
            description.mirroredWindingVariant = true;
            // As the G-buffer draw: the shell culls nothing (Initialize).
            description.cullMode = D3D12_CULL_MODE_NONE;

            if(mode == 0)
            {
                // Pushed back so the lines drawn on the same triangles pass (Renderer::RecordViewMode).
                description.depthBias = -8;
                description.slopeScaledDepthBias = -1.5f;
                description.depthBiasClamp = -0.01f;
            }
            else
            {
                description.renderTargets.count = 1;
                // F-08: created once for SDR's display image, with the FP16 variant for HDR output; colorFormat selects.
                description.renderTargets.formats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
                description.renderTarget0Variant = DXGI_FORMAT_R16G16B16A16_FLOAT;
            }

            if(mode >= 2)
            {
                description.fillMode = D3D12_FILL_MODE_WIREFRAME;
                description.depthComparison = SceneDepth::NearerOrEqual;
                description.depthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
                description.alphaBlend = mode == 3;
            }

            Pipeline& pipeline = kind == 0 ? m_viewModePatchPipelines[mode][variant] : m_viewModeFlatPipelines[mode][variant];
            created = description.meshShader && description.pixelShader && pipeline.Initialize(device, description);
        }
    }

    if(!created)
    {
        Log::Warning("Close-range displacement: view mode " + std::to_string(mode) + " pipelines are unavailable.");

        for(unsigned int variant = 0; variant < VariantCount; ++variant)
        {
            m_viewModePatchPipelines[mode][variant].Shutdown();
            m_viewModeFlatPipelines[mode][variant].Shutdown();
        }
    }

    return created;
}

bool DisplacementPass::RecordViewModeDraws(ID3D12GraphicsCommandList* commandList, ID3D12Device* device,
    std::uint64_t frameSerial, unsigned int mode, D3D12_GPU_VIRTUAL_ADDRESS cameraConstants, DXGI_FORMAT colorFormat,
    DXGI_FORMAT depthFormat)
{
    if(!m_initialized || mode >= ViewModeCount || m_viewModeFrameSerial != frameSerial || m_viewModeDraws.empty() ||
        m_viewModeMeshConstants == 0 || !InitializeViewModePipelines(device, mode, colorFormat, depthFormat))
    {
        return false;
    }

    for(std::size_t draw = 0; draw < m_viewModeDraws.size(); ++draw)
    {
        const ViewModeDraw& kept = m_viewModeDraws[draw];

        for(unsigned int kind = 0; kind < 2; ++kind)
        {
            const Pipeline& pipeline = kind == 0 ? m_viewModePatchPipelines[mode][kept.variant] :
                m_viewModeFlatPipelines[mode][kept.variant];
            pipeline.Bind(commandList, kept.mirrored, colorFormat);
            commandList->SetGraphicsRoot32BitConstants(0, MaterialRootConstants + 1, kept.constants, 0);
            commandList->SetGraphicsRootConstantBufferView(1, cameraConstants);
            commandList->SetGraphicsRootConstantBufferView(2, kept.objectConstants);
            commandList->SetGraphicsRootConstantBufferView(3, m_viewModeMeshConstants);
            const std::uint64_t offset = (CounterDraws + std::uint64_t(draw) * CounterDrawStride +
                (kind == 0 ? DrawPatchArguments : DrawFlatArguments)) * sizeof(std::uint32_t);
            commandList->ExecuteIndirect(m_dispatchMeshSignature.Get(), 1, m_frame.counters.GetResource(), offset, nullptr, 0);
        }
    }

    return true;
}
