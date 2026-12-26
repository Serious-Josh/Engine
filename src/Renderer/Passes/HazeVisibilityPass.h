#pragma once

#include "Core/Log.h"
#include "Renderer/MemoryBudget.h"
#include "Debug/MemoryRegistry.h"
#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/DepthBuffer.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Passes/MistLightingModel.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/Sharc/SharcCache.h"
#include "Renderer/UploadBuffer.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <d3d12.h>
#include <wrl/client.h>

// The haze light cache (build/haze-lighting/DESIGN.md): the frame's camera-aligned volume of how much light reaches the air along each view
// ray (HazeVisibility.hlsl), read by the aerial perspective, the fog in front of glass, the authored haze and the AIR mist's ambient light.
// Each froxel holds the mean light of rays over the sphere, the sky's or what the surfaces they hit send back (Path Tracing: the SHARC
// radiance cache, Ray Tracing: the probes' hit shading), over the unoccluded sky's, and the sun's visibility. Without it the haze of a
// closed room is as bright as the air outside.
// At start: ENGINE_HAZE_SKY_VISIBILITY=0 turns it off; ENGINE_HAZE_LIGHT_CACHE=0 goes back to the visibility grid before it (sky openness
// as an on/off weight, no bounced light); ENGINE_HAZE_AMBIENT_RAYS=1 (the default) or 2 sets the rays over the sphere per froxel and
// frame, averaged over 64 frames (fewer while the view moves). Header-only so that it needs no build-system change.
class HazeVisibilityPass
{
public:
    struct Inputs
    {
        // The unjittered camera, and the depth of what the haze is drawn over.
        Matrix4 viewProjection;
        Vector3 cameraPosition{0.0f, 0.0f, 0.0f};
        DepthBuffer* depth = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS topLevel = 0;
        // Toward the sun, or the moon while the sun is down.
        Vector3 directionToLight{0.0f, 1.0f, 0.0f};
        // The air's extinction per metre at the camera.
        float extinction = 0.0f;
        // A frame records the volume once; the history is dropped when frames were skipped.
        std::uint64_t frameSerial = 0;

        // The light cache's. The environment (its source texture and diffuse irradiance cube, shader-readable) and the scene's hit data.
        std::uint32_t environmentIndex = UINT32_MAX;
        std::uint32_t irradianceIndex = UINT32_MAX;
        std::uint32_t instanceDataIndex = UINT32_MAX;
        std::uint32_t materialBufferIndex = UINT32_MAX;
        float emissionScale = 0.0f;
        // Path Tracing: this frame's resolved SHARC cache; null: hits take the froxel's own mean light.
        const SharcCache::Constants* sharc = nullptr;
        // Ray Tracing: this frame's shadow maps (UINT32_MAX: none, as for Path Tracing), probes, Light table and sun.
        std::uint32_t shadowDataIndex = UINT32_MAX;
        std::uint32_t probeDataIndex = UINT32_MAX;
        std::uint32_t lightBufferIndex = UINT32_MAX;
        std::uint32_t lightCount = 0;
        Vector3 sunDirectionToLight{0.0f, 1.0f, 0.0f};
        Vector3 sunRadiance{0.0f, 0.0f, 0.0f};
        // The sky's frame data, for the clouds' shadow on that sun; UINT32_MAX: none.
        std::uint32_t skyFrameInfoIndex = UINT32_MAX;
        // Whether NVIDIA SHARC can run here (its shader headers, or the packaged twin, are there).
        bool sharcAvailable = false;
    };

    static bool Enabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_HAZE_SKY_VISIBILITY");
            return !(value && std::strcmp(value, "0") == 0);
        }();
        return enabled;
    }

    static bool LightCache()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_HAZE_LIGHT_CACHE");
            return !(value && std::strcmp(value, "0") == 0);
        }();
        return enabled;
    }

    static std::uint32_t AmbientRays()
    {
        static const std::uint32_t rays = []
        {
            const char* value = std::getenv("ENGINE_HAZE_AMBIENT_RAYS");
            return value && std::strcmp(value, "2") == 0 ? 2u : 1u;
        }();
        return rays;
    }

    // Records the volume unless this frame already did, and returns its SRV (pixel and compute shaders), UINT32_MAX without one. Changes
    // the list's descriptor heaps and compute state; the depth's state is restored. Between recordings every texture is shader-readable,
    // so an abandoned command list leaves no wrong state behind.
    std::uint32_t Record(ID3D12Device* device, ID3D12GraphicsCommandList* commandList, ShaderLibrary& shaderLibrary, DescriptorHeap& heap,
        UploadBuffer& uploadBuffer, const Inputs& inputs)
    {
        if(!inputs.depth || inputs.topLevel == 0 || !Ensure(device, shaderLibrary, heap, inputs.sharcAvailable))
        {
            return UINT32_MAX;
        }

        if(m_recorded && inputs.frameSerial == m_frameSerial)
        {
            return m_result.srv;
        }

        struct Constants
        {
            Matrix4 inverseViewProjection;
            Matrix4 previousViewProjection;
            float cameraPosition[3];
            std::uint32_t frameIndex;
            float previousCameraPosition[3];
            std::uint32_t historyValid;
            float directionToLight[3];
            float extinction;
            std::uint32_t depthIndex;
            std::uint32_t previousIndex;
            std::uint32_t tracedIndex;
            std::uint32_t outputIndex;
            float openLow;
            float openHigh;
            std::uint32_t previousLengthIndex;
            std::uint32_t lengthIndex;
            std::uint32_t lightFlags;
            std::uint32_t ambientRays;
            float historyFrames;
            float emissionScale;
            std::uint32_t environmentIndex;
            std::uint32_t irradianceIndex;
            std::uint32_t instanceDataIndex;
            std::uint32_t materialBufferIndex;
            std::uint32_t shadowDataIndex;
            std::uint32_t probeDataIndex;
            std::uint32_t lightBufferIndex;
            std::uint32_t lightCount;
            float sunDirectionToLight[3];
            std::uint32_t skyFrameInfoIndex;
            float sunRadiance[3];
            float padding1;
            std::uint32_t sharcHashEntriesIndex;
            std::uint32_t sharcAccumulationIndex;
            std::uint32_t sharcResolvedIndex;
            std::uint32_t sharcCapacity;
            float sharcCameraPosition[3];
            float sharcSceneScale;
            float sharcRadianceScale;
            std::uint32_t sharcStableIndex;
            std::uint32_t padding2[2];
        };
        static_assert(sizeof(Constants) == 336, "HazeVisibility.hlsl's HazeVisibilityConstants.");

        Volume& previous = m_traced[m_latest];
        Volume& traced = m_traced[1u - m_latest];
        const Vector3 toLight = inputs.directionToLight.Normalized();
        Constants constants{};
        constants.inverseViewProjection = inputs.viewProjection.Inverse();
        constants.previousViewProjection = m_previousViewProjection;
        constants.cameraPosition[0] = inputs.cameraPosition.x;
        constants.cameraPosition[1] = inputs.cameraPosition.y;
        constants.cameraPosition[2] = inputs.cameraPosition.z;
        constants.frameIndex = static_cast<std::uint32_t>(inputs.frameSerial);
        constants.previousCameraPosition[0] = m_previousCameraPosition.x;
        constants.previousCameraPosition[1] = m_previousCameraPosition.y;
        constants.previousCameraPosition[2] = m_previousCameraPosition.z;
        constants.historyValid = m_recorded && inputs.frameSerial - m_frameSerial <= 2u ? 1u : 0u;
        constants.directionToLight[0] = toLight.x;
        constants.directionToLight[1] = toLight.y;
        constants.directionToLight[2] = toLight.z;
        constants.extinction = inputs.extinction;
        constants.depthIndex = inputs.depth->GetSRVIndex();
        constants.previousIndex = previous.srv;
        constants.tracedIndex = traced.uav;
        constants.outputIndex = m_result.uav;
        // The daylight exposure probe's ramp (AutoExposurePass::Settings): a street canyon sees 0.19 or more of the sky, a room about none.
        constants.openLow = 0.03f;
        constants.openHigh = 0.12f;
        constants.skyFrameInfoIndex = UINT32_MAX;

        // The twin pipeline always looks hits up in the cache, so it runs only with this frame's.
        const bool sharc = LightCache() && inputs.sharc && m_sharcReady;

        if(LightCache())
        {
            constants.previousLengthIndex = m_length[m_latest].srv;
            constants.lengthIndex = m_length[1u - m_latest].uav;
            // AIR humidity H0: R over HazeLightReference, uncapped, unless ENGINE_MIST_AMBIENT_LEGACY=1.
            constants.lightFlags = (sharc ? LightSharc : 0u) | (inputs.shadowDataIndex != UINT32_MAX ? LightHitShading : 0u) |
                (MistLightingModel::AmbientLegacy() ? 0u : LightReference);
            constants.ambientRays = AmbientRays();
            constants.historyFrames = 64.0f;
            constants.emissionScale = inputs.emissionScale;
            constants.environmentIndex = inputs.environmentIndex;
            constants.irradianceIndex = inputs.irradianceIndex;
            constants.instanceDataIndex = inputs.instanceDataIndex;
            constants.materialBufferIndex = inputs.materialBufferIndex;
            constants.shadowDataIndex = inputs.shadowDataIndex;
            constants.probeDataIndex = inputs.probeDataIndex;
            constants.lightBufferIndex = inputs.lightBufferIndex;
            constants.lightCount = inputs.lightCount;
            const Vector3 toSun = inputs.sunDirectionToLight.Normalized();
            constants.sunDirectionToLight[0] = toSun.x;
            constants.sunDirectionToLight[1] = toSun.y;
            constants.sunDirectionToLight[2] = toSun.z;
            constants.skyFrameInfoIndex = inputs.skyFrameInfoIndex;
            constants.sunRadiance[0] = inputs.sunRadiance.x;
            constants.sunRadiance[1] = inputs.sunRadiance.y;
            constants.sunRadiance[2] = inputs.sunRadiance.z;
        }

        if(sharc)
        {
            constants.sharcHashEntriesIndex = inputs.sharc->hashEntriesIndex;
            constants.sharcAccumulationIndex = inputs.sharc->accumulationIndex;
            constants.sharcResolvedIndex = inputs.sharc->resolvedIndex;
            constants.sharcCapacity = inputs.sharc->capacity;
            constants.sharcCameraPosition[0] = inputs.sharc->cameraPosition[0];
            constants.sharcCameraPosition[1] = inputs.sharc->cameraPosition[1];
            constants.sharcCameraPosition[2] = inputs.sharc->cameraPosition[2];
            constants.sharcSceneScale = inputs.sharc->sceneScale;
            constants.sharcRadianceScale = inputs.sharc->radianceScale;
            constants.sharcStableIndex = inputs.sharc->stableIndex;
        }

        const D3D12_GPU_VIRTUAL_ADDRESS traceConstants =
            uploadBuffer.Allocate(&constants, sizeof(constants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
        constants.tracedIndex = traced.srv;
        const D3D12_GPU_VIRTUAL_ADDRESS integrateConstants =
            uploadBuffer.Allocate(&constants, sizeof(constants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

        if(traceConstants == 0 || integrateConstants == 0)
        {
            Log::Error("Failed to allocate the haze light cache's constants; haze is lit as in open air this frame.");
            return UINT32_MAX;
        }

        ID3D12DescriptorHeap* heaps[] = {heap.GetHeap()};
        commandList->SetDescriptorHeaps(1, heaps);
        const D3D12_RESOURCE_STATES depthState = inputs.depth->GetState();
        inputs.depth->Transition(commandList, ShaderRead);
        Volume& length = m_length[1u - m_latest];
        Transition(commandList, {&traced, &length}, ShaderRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        (sharc ? m_sharcTracePipeline : m_tracePipeline).Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, traceConstants);
        commandList->SetComputeRootShaderResourceView(1, inputs.topLevel);
        commandList->Dispatch(Width / 4u, Height / 4u, Slices / 4u);
        Transition(commandList, {&traced, &length}, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, ShaderRead);
        Transition(commandList, {&m_result}, ShaderRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_integratePipeline.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, integrateConstants);
        commandList->Dispatch((Width + 7u) / 8u, (Height + 7u) / 8u, 1u);
        Transition(commandList, {&m_result}, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, ShaderRead);
        inputs.depth->Transition(commandList, depthState);

        m_latest = 1u - m_latest;
        m_previousViewProjection = inputs.viewProjection;
        m_previousCameraPosition = inputs.cameraPosition;
        m_frameSerial = inputs.frameSerial;
        m_recorded = true;
        return m_result.srv;
    }

    // The next recorded frame starts without history.
    void InvalidateHistory() noexcept
    {
        m_recorded = false;
    }

    // Only after the renderer's checked GPU drain.
    void Shutdown()
    {
        for(Volume* volume : {&m_traced[0], &m_traced[1], &m_length[0], &m_length[1], &m_result})
        {
            if(m_heap)
            {
                for(const std::uint32_t index : {volume->srv, volume->uav})
                {
                    if(index != UINT32_MAX)
                    {
                        m_heap->Free(index);
                    }
                }
            }

            *volume = {};
        }

        m_tracePipeline.Shutdown();
        m_sharcTracePipeline.Shutdown();
        m_integratePipeline.Shutdown();
        m_heap = nullptr;
        m_ready = false;
        m_sharcReady = false;
        m_failed = false;
        m_recorded = false;
    }

private:
    // HazeVisibility.hlsli's HAZE_VISIBILITY_SIZE.
    static constexpr std::uint32_t Width = 64;
    static constexpr std::uint32_t Height = 36;
    static constexpr std::uint32_t Slices = 32;
    // HazeVisibility.hlsl's HAZE_LIGHT_*.
    static constexpr std::uint32_t LightSharc = 1;
    static constexpr std::uint32_t LightHitShading = 2;
    static constexpr std::uint32_t LightReference = 4;
    static constexpr D3D12_RESOURCE_STATES ShaderRead =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    struct Volume
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        std::uint32_t srv = UINT32_MAX;
        std::uint32_t uav = UINT32_MAX;
    };

    static void Transition(ID3D12GraphicsCommandList* commandList, std::initializer_list<Volume*> volumes, D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after)
    {
        for(Volume* volume : volumes)
        {
            // The visibility grid has no history lengths.
            if(!volume->resource)
            {
                continue;
            }

            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = volume->resource.Get();
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = before;
            barrier.Transition.StateAfter = after;
            commandList->ResourceBarrier(1, &barrier);
        }
    }

    bool CreatePipeline(ID3D12Device* device, ShaderLibrary& shaderLibrary, const char* path, const char* entryPoint, bool topLevel,
        ComputePipeline& target)
    {
        ShaderDescription shaderDescription{};
        shaderDescription.path = path;
        shaderDescription.entryPoint = entryPoint;
        shaderDescription.stage = ShaderStage::Compute;
        Shader* shader = shaderLibrary.Load(shaderDescription);

        if(!shader)
        {
            return false;
        }

        ComputePipelineDescription description{};
        description.computeShader = shader;
        RootParameterDescription constants{};
        constants.type = RootParameterType::ConstantBuffer;
        constants.shaderRegister = 0;
        constants.visibility = D3D12_SHADER_VISIBILITY_ALL;
        description.rootParameters.push_back(constants);

        if(topLevel)
        {
            RootParameterDescription scene{};
            scene.type = RootParameterType::ShaderResource;
            scene.shaderRegister = 0;
            scene.visibility = D3D12_SHADER_VISIBILITY_ALL;
            description.rootParameters.push_back(scene);
        }

        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        description.staticSamplers.push_back(sampler);
        description.staticSamplers.push_back(PathTraceMaterialSampler(1));
        return target.Initialize(device, description);
    }

    bool CreateVolume(ID3D12Device* device, DescriptorHeap& heap, const wchar_t* name, DXGI_FORMAT format, std::uint32_t depth, Volume& volume)
    {
        D3D12_HEAP_PROPERTIES properties{};
        properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        description.Width = Width;
        description.Height = Height;
        description.DepthOrArraySize = static_cast<UINT16>(depth);
        description.MipLevels = 1;
        description.Format = format;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        if(FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description, ShaderRead, nullptr,
            IID_PPV_ARGS(&volume.resource))))
        {
            return false;
        }

        volume.resource->SetName(name);
        MemoryRegistry::TrackResource(volume.resource, MemoryCategory::CoreRenderer);
        MemoryBudget::CountCommitted(volume.resource.Get(), MemoryBudget::Category::RenderTargets);
        volume.srv = heap.Allocate();
        volume.uav = heap.Allocate();

        if(volume.srv == UINT32_MAX || volume.uav == UINT32_MAX)
        {
            return false;
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture3D.MipLevels = 1;
        device->CreateShaderResourceView(volume.resource.Get(), &view, heap.GetCPUHandle(volume.srv));
        D3D12_UNORDERED_ACCESS_VIEW_DESC access{};
        access.Format = format;
        access.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        access.Texture3D.WSize = depth;
        device->CreateUnorderedAccessView(volume.resource.Get(), nullptr, &access, heap.GetCPUHandle(volume.uav));
        return true;
    }

    // Creates the pipelines and volumes at the first frame that draws haze; a failure is logged once and leaves the haze unblocked.
    bool Ensure(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& heap, bool sharcAvailable)
    {
        if(m_ready || m_failed)
        {
            return m_ready;
        }

        const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
        m_heap = &heap;
        const bool light = LightCache();
        const DXGI_FORMAT format = light ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R16G16B16A16_UNORM;
        m_ready = CreatePipeline(device, shaderLibrary, "HazeVisibility.hlsl", light ? "CSTraceLight" : "CSTrace", true, m_tracePipeline) &&
            CreatePipeline(device, shaderLibrary, "HazeVisibility.hlsl", light ? "CSIntegrateLight" : "CSIntegrate", false,
                m_integratePipeline) &&
            CreateVolume(device, heap, L"Haze Light Traced 0", format, Slices, m_traced[0]) &&
            CreateVolume(device, heap, L"Haze Light Traced 1", format, Slices, m_traced[1]) &&
            (!light || (CreateVolume(device, heap, L"Haze Light History Length 0", DXGI_FORMAT_R8_UNORM, Slices, m_length[0]) &&
                CreateVolume(device, heap, L"Haze Light History Length 1", DXGI_FORMAT_R8_UNORM, Slices, m_length[1]))) &&
            // The means, then the slices' own values (HazeVisibility.hlsli).
            CreateVolume(device, heap, L"Haze Light", format, 2u * Slices, m_result);

        if(m_ready && light && sharcAvailable)
        {
            m_sharcReady = CreatePipeline(device, shaderLibrary, "HazeVisibilitySharc.hlsl", "CSTraceLight", true, m_sharcTracePipeline);

            if(!m_sharcReady)
            {
                Log::Error("The haze light cache cannot read the SHARC radiance cache; haze in Path Tracing gets no bounced light.");
            }
        }

        if(!m_ready)
        {
            // Nothing was recorded into yet, so everything can go at once.
            Shutdown();
            m_failed = true;
            Log::Error("Failed to create the haze light cache; daylight haze is drawn indoors too.");
        }

        return m_ready;
    }

    ComputePipeline m_tracePipeline;
    // CSTraceLight with the SHARC radiance cache (HazeVisibilitySharc.hlsl).
    ComputePipeline m_sharcTracePipeline;
    ComputePipeline m_integratePipeline;
    std::array<Volume, 2> m_traced;
    // The light cache: the histories' lengths.
    std::array<Volume, 2> m_length;
    Volume m_result;
    DescriptorHeap* m_heap = nullptr;
    std::uint32_t m_latest = 0;
    Matrix4 m_previousViewProjection = Matrix4::Identity();
    Vector3 m_previousCameraPosition{0.0f, 0.0f, 0.0f};
    std::uint64_t m_frameSerial = 0;
    bool m_recorded = false;
    bool m_ready = false;
    bool m_sharcReady = false;
    bool m_failed = false;
};
