#pragma once

#include "Core/Log.h"
#include "Renderer/MemoryBudget.h"
#include "Debug/MemoryRegistry.h"
#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/DepthBuffer.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <d3d12.h>
#include <wrl/client.h>

// Daylight haze blocked by rooms: the frame's camera-aligned volume of how much sky and sun light reaches the air along each view ray
// (HazeVisibility.hlsl), read by the aerial perspective, the fog in front of glass and the authored haze. Without it the haze of a closed
// room is as bright as the air outside. ENGINE_HAZE_SKY_VISIBILITY=0 turns it off. Header-only so that it needs no build-system change.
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

    // Records the volume unless this frame already did, and returns its SRV (pixel and compute shaders), UINT32_MAX without one. Changes
    // the list's descriptor heaps and compute state; the depth's state is restored. Between recordings every texture is shader-readable,
    // so an abandoned command list leaves no wrong state behind.
    std::uint32_t Record(ID3D12Device* device, ID3D12GraphicsCommandList* commandList, ShaderLibrary& shaderLibrary, DescriptorHeap& heap,
        UploadBuffer& uploadBuffer, const Inputs& inputs)
    {
        if(!inputs.depth || inputs.topLevel == 0 || !Ensure(device, shaderLibrary, heap))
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
            std::uint32_t padding[2];
        };
        static_assert(sizeof(Constants) == 208, "HazeVisibility.hlsl's HazeVisibilityConstants.");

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
        const D3D12_GPU_VIRTUAL_ADDRESS traceConstants =
            uploadBuffer.Allocate(&constants, sizeof(constants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
        constants.tracedIndex = traced.srv;
        const D3D12_GPU_VIRTUAL_ADDRESS integrateConstants =
            uploadBuffer.Allocate(&constants, sizeof(constants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

        if(traceConstants == 0 || integrateConstants == 0)
        {
            Log::Error("Failed to allocate the haze visibility's constants; haze is not blocked this frame.");
            return UINT32_MAX;
        }

        ID3D12DescriptorHeap* heaps[] = {heap.GetHeap()};
        commandList->SetDescriptorHeaps(1, heaps);
        const D3D12_RESOURCE_STATES depthState = inputs.depth->GetState();
        inputs.depth->Transition(commandList, ShaderRead);
        Transition(commandList, {&traced}, ShaderRead, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_tracePipeline.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, traceConstants);
        commandList->SetComputeRootShaderResourceView(1, inputs.topLevel);
        commandList->Dispatch(Width / 4u, Height / 4u, Slices / 4u);
        Transition(commandList, {&traced}, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, ShaderRead);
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

    // Only after the renderer's checked GPU drain.
    void Shutdown()
    {
        for(Volume* volume : {&m_traced[0], &m_traced[1], &m_result})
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
        m_integratePipeline.Shutdown();
        m_heap = nullptr;
        m_ready = false;
        m_failed = false;
        m_recorded = false;
    }

private:
    // HazeVisibility.hlsli's HAZE_VISIBILITY_SIZE.
    static constexpr std::uint32_t Width = 64;
    static constexpr std::uint32_t Height = 36;
    static constexpr std::uint32_t Slices = 32;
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
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = volume->resource.Get();
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = before;
            barrier.Transition.StateAfter = after;
            commandList->ResourceBarrier(1, &barrier);
        }
    }

    bool CreatePipeline(ID3D12Device* device, ShaderLibrary& shaderLibrary, const char* entryPoint, bool topLevel, ComputePipeline& target)
    {
        ShaderDescription shaderDescription{};
        shaderDescription.path = "HazeVisibility.hlsl";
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
        return target.Initialize(device, description);
    }

    bool CreateVolume(ID3D12Device* device, DescriptorHeap& heap, const wchar_t* name, Volume& volume)
    {
        constexpr DXGI_FORMAT Format = DXGI_FORMAT_R16G16B16A16_UNORM;
        D3D12_HEAP_PROPERTIES properties{};
        properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        description.Width = Width;
        description.Height = Height;
        description.DepthOrArraySize = static_cast<UINT16>(Slices);
        description.MipLevels = 1;
        description.Format = Format;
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
        view.Format = Format;
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        view.Texture3D.MipLevels = 1;
        device->CreateShaderResourceView(volume.resource.Get(), &view, heap.GetCPUHandle(volume.srv));
        D3D12_UNORDERED_ACCESS_VIEW_DESC access{};
        access.Format = Format;
        access.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        access.Texture3D.WSize = Slices;
        device->CreateUnorderedAccessView(volume.resource.Get(), nullptr, &access, heap.GetCPUHandle(volume.uav));
        return true;
    }

    // Creates the pipelines and volumes at the first frame that draws haze; a failure is logged once and leaves the haze unblocked.
    bool Ensure(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& heap)
    {
        if(m_ready || m_failed)
        {
            return m_ready;
        }

        const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
        m_heap = &heap;
        m_ready = CreatePipeline(device, shaderLibrary, "CSTrace", true, m_tracePipeline) &&
            CreatePipeline(device, shaderLibrary, "CSIntegrate", false, m_integratePipeline) &&
            CreateVolume(device, heap, L"Haze Visibility Traced 0", m_traced[0]) &&
            CreateVolume(device, heap, L"Haze Visibility Traced 1", m_traced[1]) &&
            CreateVolume(device, heap, L"Haze Visibility", m_result);

        if(!m_ready)
        {
            // Nothing was recorded into yet, so everything can go at once.
            Shutdown();
            m_failed = true;
            Log::Error("Failed to create the haze visibility volume; daylight haze is drawn indoors too.");
        }

        return m_ready;
    }

    ComputePipeline m_tracePipeline;
    ComputePipeline m_integratePipeline;
    std::array<Volume, 2> m_traced;
    Volume m_result;
    DescriptorHeap* m_heap = nullptr;
    std::uint32_t m_latest = 0;
    Matrix4 m_previousViewProjection = Matrix4::Identity();
    Vector3 m_previousCameraPosition{0.0f, 0.0f, 0.0f};
    std::uint64_t m_frameSerial = 0;
    bool m_recorded = false;
    bool m_ready = false;
    bool m_failed = false;
};
