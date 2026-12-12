#include "Buffer.h"
#include "Debug/FrameResourceObserver.h"
#include "Debug/MemoryRegistry.h"
#include "DescriptorHeap.h"
#include "MeshArena.h"
#include "ResourceUploader.h"
#include "TextureMemoryAllocator.h"

#include <cstdint>
#include <utility>

Buffer::Buffer(Buffer&& other) noexcept
    : m_resource(other.m_resource), m_meshRange(std::move(other.m_meshRange)), m_descriptorHeap(other.m_descriptorHeap),
      m_descriptorIndex(other.m_descriptorIndex), m_uavDescriptorIndex(other.m_uavDescriptorIndex)
{
    m_resourceState.TakeFrom(other.m_resourceState, D3D12_RESOURCE_STATE_COMMON);
    other.m_resource = nullptr;
    other.m_descriptorHeap = nullptr;
    other.m_descriptorIndex = UINT_MAX;
    other.m_uavDescriptorIndex = UINT_MAX;
}

Buffer& Buffer::operator=(Buffer&& other) noexcept
{
    if (this != &other)
    {
        Shutdown();

        m_resource = other.m_resource;
        m_meshRange = std::move(other.m_meshRange);
        m_descriptorHeap = other.m_descriptorHeap;
        m_descriptorIndex = other.m_descriptorIndex;
        m_uavDescriptorIndex = other.m_uavDescriptorIndex;

        m_resourceState.TakeFrom(other.m_resourceState, D3D12_RESOURCE_STATE_COMMON);
        other.m_resource = nullptr;
        other.m_descriptorHeap = nullptr;
        other.m_descriptorIndex = UINT_MAX;

        other.m_uavDescriptorIndex = UINT_MAX;
    }

    return *this;
}

bool Buffer::Initialize(

    ID3D12Device* device,
    ResourceUploader& uploader,
    const void* data,
    size_t size,
    D3D12_RESOURCE_STATES finalState,
    bool meshData)
{
    if (!device || !data || size == 0)
    {
        return false;
    }

    if (meshData)
    {
        m_meshRange = MeshArena::AllocateMeshData(device, size);
    }

    if (m_meshRange)
    {
        m_resource = m_meshRange->GetResource();
        m_resource->AddRef();

        if (!uploader.UploadBuffer(m_resource, data, size, MeshArena::ReadState, m_meshRange->GetOffset()))
        {
            Shutdown();
            return false;
        }

        m_resourceState.Reset(MeshArena::ReadState);
        return true;
    }

    D3D12_HEAP_PROPERTIES heapProperties{};

    heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC resourceDescription{};

    resourceDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;

    resourceDescription.Width = size;
    resourceDescription.Height = 1;
    resourceDescription.DepthOrArraySize = 1;
    resourceDescription.MipLevels = 1;

    resourceDescription.Format = DXGI_FORMAT_UNKNOWN;
    resourceDescription.SampleDesc.Count = 1;
    resourceDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    HRESULT result = E_FAIL;

    {
        // Engine-owned memory: the upload below writes every byte and activates the buffer first (TextureMemoryAllocator.h).
        const TextureMemoryAllocator::ActivatedBufferScope placement;
        result = TextureMemoryAllocator::CreateBuffer(device, resourceDescription, D3D12_RESOURCE_STATE_COMMON, &m_resource);
    }

    if (FAILED(result))
    {
        m_resource = nullptr;
        result = device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &resourceDescription,
                                                 D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&m_resource));
    }

    if (FAILED(result))
    {
        return false;
    }

    MemoryRegistry::TrackResource(m_resource);

    if (!uploader.UploadBuffer(m_resource, data, size, finalState))
    {
        Shutdown();
        return false;
    }

    m_resourceState.Reset(finalState);

    return true;
}

bool Buffer::InitializeGPUWritable(

    ID3D12Device* device,
    size_t capacityBytes)
{
    return AllocateGPUWritable(device, capacityBytes, D3D12_RESOURCE_STATE_COMMON);
}

bool Buffer::InitializeGPUWritableSeeded(
    ID3D12Device* device,
    ResourceUploader& uploader,
    const void* data,
    size_t size,
    size_t capacityBytes,
    D3D12_RESOURCE_STATES finalState)
{
    // Committed: the upload writes only `size` of `capacityBytes`, and the rest stays zeroed as it always did.
    if (!data || size == 0 || size > capacityBytes ||

        !AllocateGPUWritable(device, capacityBytes, D3D12_RESOURCE_STATE_COMMON, false))
    {
        return false;
    }

    // UploadBuffer returns false only before submission; uncertain completion
    // terminates the process rather than allowing destination teardown.

    if (!uploader.UploadBuffer(m_resource, data, size, finalState))
    {
        Shutdown();

        return false;
    }

    // CopyBufferRegion promotes COMMON to COPY_DEST. The uploader's barrier
    // establishes finalState within that submission, but buffers decay to
    // COMMON when ExecuteCommandLists completes (even after explicit barriers).
    // Its synchronous wait has confirmed that decay. Subsequent reads promote
    // from COMMON; Transition() also starts from this actual completed state.
    m_resourceState.Reset(D3D12_RESOURCE_STATE_COMMON);
    return true;
}

bool Buffer::AllocateGPUWritable(
    ID3D12Device* device,
    size_t capacityBytes,
    D3D12_RESOURCE_STATES initialState,
    bool placementAllowed)
{
    if (!device ||
        capacityBytes == 0 ||
        capacityBytes % sizeof(std::uint32_t) != 0 ||
        capacityBytes / sizeof(std::uint32_t) > UINT_MAX)
    {
        return false;
    }

    if (m_resource ||
        m_descriptorHeap ||
        m_descriptorIndex != UINT_MAX)
    {
        return false;
    }

    D3D12_HEAP_PROPERTIES heapProperties{};
    heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC resourceDescription{};

    resourceDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    resourceDescription.Width = capacityBytes;
    resourceDescription.Height = 1;
    resourceDescription.DepthOrArraySize = 1;

    resourceDescription.MipLevels = 1;
    resourceDescription.Format = DXGI_FORMAT_UNKNOWN;
    resourceDescription.SampleDesc.Count = 1;
    resourceDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    resourceDescription.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ID3D12Resource* resource = nullptr;

    // Engine-owned memory on the render thread (zero-filled when the allocator activates it) or for an owner that activates
    // it (TextureMemoryAllocator.h); committed otherwise.
    HRESULT result = placementAllowed ?
        TextureMemoryAllocator::CreateBuffer(device, resourceDescription, initialState, &resource) : E_NOTIMPL;

    if (FAILED(result))
    {
        resource = nullptr;
        result = device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &resourceDescription,
                                                 initialState, nullptr, IID_PPV_ARGS(&resource));
    }

    if (FAILED(result))
    {
        return false;
    }

    MemoryRegistry::TrackResource(resource);

    m_resource = resource;
    m_resourceState.Reset(initialState);

    return true;
}

bool Buffer::PrepareReplacement(
    ID3D12Device* device,
    ResourceUploader& uploader,
    const void* data,
    size_t size,
    D3D12_RESOURCE_STATES finalState,
    Buffer& destination) const
{
    if (!device ||
        !data ||
        size == 0 ||
        !m_resource)
    {
        return false;
    }

    if (!m_descriptorHeap ||
        m_descriptorIndex == UINT_MAX ||
        size % sizeof(std::uint32_t) != 0 ||
        size / sizeof(std::uint32_t) > UINT_MAX)
    {
        return false;
    }

    if (&destination == this ||
        destination.m_resource ||
        destination.m_descriptorHeap ||
        destination.m_descriptorIndex != UINT_MAX)
    {
        return false;
    }

    return destination.Initialize(device, uploader, data, size, finalState);
}

bool Buffer::CommitReplacement(
    ID3D12Device* device,
    Buffer& prepared)
{
    if (!device ||
        &prepared == this ||
        !m_resource ||
        !m_descriptorHeap)
    {
        return false;
    }

    if (m_descriptorIndex == UINT_MAX ||
        !prepared.m_resource ||
        prepared.m_descriptorHeap ||
        prepared.m_descriptorIndex != UINT_MAX)
    {
        return false;
    }

    const D3D12_RESOURCE_DESC description = prepared.m_resource->GetDesc();

    if (description.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || description.Width == 0 ||

        description.Width % sizeof(std::uint32_t) != 0 || description.Width / sizeof(std::uint32_t) > UINT_MAX)
    {
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDescription{};
    srvDescription.Format = DXGI_FORMAT_R32_TYPELESS;
    srvDescription.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srvDescription.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

    srvDescription.Buffer.FirstElement = 0;
    srvDescription.Buffer.NumElements = static_cast<UINT>(description.Width / sizeof(std::uint32_t));
    srvDescription.Buffer.StructureByteStride = 0;
    srvDescription.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

    // The caller must ensure that all GPU work using
    // the old resource and descriptor has completed.
    device->CreateShaderResourceView(prepared.m_resource, &srvDescription,
                                     m_descriptorHeap->GetCPUHandle(m_descriptorIndex));

    ID3D12Resource* previous = m_resource;

    m_resource = prepared.m_resource;
    m_resourceState.Reset(prepared.m_resourceState.Get());
    prepared.m_resource = nullptr;

    previous->Release();
    m_meshRange = std::move(prepared.m_meshRange);

    return true;
}

bool Buffer::ReplaceData(
    ID3D12Device* device,
    ResourceUploader& uploader,
    const void* data,
    size_t size,
    D3D12_RESOURCE_STATES finalState)
{
    if (!device ||
        !data ||
        size == 0 ||
        !m_resource)
    {
        return false;
    }

    if (!m_descriptorHeap ||
        m_descriptorIndex == UINT_MAX ||
        size % sizeof(std::uint32_t) != 0 ||
        size / sizeof(std::uint32_t) > UINT_MAX)
    {
        return false;
    }

    D3D12_HEAP_PROPERTIES heapProperties{};
    heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC resourceDescription{};
    resourceDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;

    resourceDescription.Width = size;
    resourceDescription.Height = 1;
    resourceDescription.DepthOrArraySize = 1;
    resourceDescription.MipLevels = 1;

    resourceDescription.Format = DXGI_FORMAT_UNKNOWN;
    resourceDescription.SampleDesc.Count = 1;
    resourceDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ID3D12Resource* replacement = nullptr;
    HRESULT result = E_FAIL;

    {
        // Engine-owned memory: the upload below writes every byte and activates the buffer first (TextureMemoryAllocator.h).
        const TextureMemoryAllocator::ActivatedBufferScope placement;
        result = TextureMemoryAllocator::CreateBuffer(device, resourceDescription, D3D12_RESOURCE_STATE_COPY_DEST,
            &replacement);
    }

    if (FAILED(result))
    {
        replacement = nullptr;
        result = device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &resourceDescription,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&replacement));
    }

    if (FAILED(result))
    {
        return false;
    }

    MemoryRegistry::TrackResource(replacement);

    if (!uploader.UploadBuffer(replacement, data, size, finalState))
    {
        replacement->Release();
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDescription{};

    srvDescription.Format = DXGI_FORMAT_R32_TYPELESS;

    srvDescription.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srvDescription.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

    srvDescription.Buffer.FirstElement = 0;
    srvDescription.Buffer.NumElements = static_cast<UINT>(size / sizeof(std::uint32_t));
    srvDescription.Buffer.StructureByteStride = 0;
    srvDescription.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

    // Caller must have completed all GPU work referencing
    // the previous resource and its descriptor.
    device->CreateShaderResourceView(replacement, &srvDescription, m_descriptorHeap->GetCPUHandle(m_descriptorIndex));

    ID3D12Resource* previous = m_resource;
    m_resource = replacement;
    m_resourceState.Reset(finalState);
    previous->Release();
    m_meshRange.reset();

    return true;
}

bool Buffer::CreateRawSRV(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap)
{
    if (!device || !m_resource || m_descriptorIndex != UINT_MAX ||
        (m_descriptorHeap && m_descriptorHeap != &descriptorHeap))
    {
        return false;
    }

    m_descriptorIndex = descriptorHeap.Allocate();

    if (m_descriptorIndex == UINT_MAX)
    {
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDescription{};
    srvDescription.Format = DXGI_FORMAT_R32_TYPELESS;

    srvDescription.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srvDescription.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

    srvDescription.Buffer.FirstElement = GetOffset() / 4;
    srvDescription.Buffer.NumElements = static_cast<UINT>(GetSize() / 4);
    srvDescription.Buffer.StructureByteStride = 0;
    srvDescription.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

    device->CreateShaderResourceView(m_resource, &srvDescription, descriptorHeap.GetCPUHandle(m_descriptorIndex));

    m_descriptorHeap = &descriptorHeap;

    return true;
}

bool Buffer::CreateStructuredSRV(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap,
    std::uint32_t stride)
{
    if (!device || !m_resource || m_descriptorIndex != UINT_MAX || stride == 0 ||
        (m_descriptorHeap && m_descriptorHeap != &descriptorHeap))
    {
        return false;
    }

    const D3D12_RESOURCE_DESC description = m_resource->GetDesc();

    if (description.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || GetSize() == 0 ||
        GetSize() % stride != 0 || GetOffset() % stride != 0 || GetSize() / stride > UINT_MAX)
    {
        return false;
    }

    m_descriptorIndex = descriptorHeap.Allocate();

    if (m_descriptorIndex == UINT_MAX)
    {
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDescription{};
    srvDescription.Format = DXGI_FORMAT_UNKNOWN;
    srvDescription.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srvDescription.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDescription.Buffer.FirstElement = GetOffset() / stride;
    srvDescription.Buffer.NumElements = static_cast<UINT>(GetSize() / stride);
    srvDescription.Buffer.StructureByteStride = stride;
    srvDescription.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;

    device->CreateShaderResourceView(m_resource, &srvDescription, descriptorHeap.GetCPUHandle(m_descriptorIndex));

    m_descriptorHeap = &descriptorHeap;

    return true;
}

bool Buffer::CreateRawUAV(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap)
{
    if (!device || !m_resource || m_uavDescriptorIndex != UINT_MAX)
    {
        return false;
    }

    if (m_descriptorHeap && m_descriptorHeap != &descriptorHeap)
    {
        return false;
    }

    const D3D12_RESOURCE_DESC description = m_resource->GetDesc();

    if (description.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        !(description.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        description.Width == 0 ||
        description.Width % sizeof(std::uint32_t) != 0)
    {
        return false;
    }

    if (description.Width / sizeof(std::uint32_t) > UINT_MAX)
    {
        return false;
    }

    const unsigned int index = descriptorHeap.Allocate();

    if (index == UINT_MAX)
    {
        return false;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDescription{};
    uavDescription.Format = DXGI_FORMAT_R32_TYPELESS;
    uavDescription.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uavDescription.Buffer.FirstElement = 0;

    uavDescription.Buffer.NumElements = static_cast<UINT>(description.Width / sizeof(std::uint32_t));
    uavDescription.Buffer.StructureByteStride = 0;

    uavDescription.Buffer.CounterOffsetInBytes = 0;
    uavDescription.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;

    device->CreateUnorderedAccessView(m_resource, nullptr, &uavDescription, descriptorHeap.GetCPUHandle(index));

    m_uavDescriptorIndex = index;
    m_descriptorHeap = &descriptorHeap;

    return true;
}

bool Buffer::CreateStructuredUAV(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap,
    std::uint32_t stride)
{
    if (!device || !m_resource || m_uavDescriptorIndex != UINT_MAX || stride == 0)
    {
        return false;
    }

    if (m_descriptorHeap && m_descriptorHeap != &descriptorHeap)
    {
        return false;
    }

    const D3D12_RESOURCE_DESC description = m_resource->GetDesc();

    if (description.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
        !(description.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        description.Width == 0 ||
        description.Width % stride != 0 ||
        description.Width / stride > UINT_MAX)
    {
        return false;
    }

    const unsigned int index = descriptorHeap.Allocate();

    if (index == UINT_MAX)
    {
        return false;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDescription{};
    uavDescription.Format = DXGI_FORMAT_UNKNOWN;
    uavDescription.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uavDescription.Buffer.FirstElement = 0;
    uavDescription.Buffer.NumElements = static_cast<UINT>(description.Width / stride);
    uavDescription.Buffer.StructureByteStride = stride;
    uavDescription.Buffer.CounterOffsetInBytes = 0;
    uavDescription.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;

    device->CreateUnorderedAccessView(m_resource, nullptr, &uavDescription, descriptorHeap.GetCPUHandle(index));

    m_uavDescriptorIndex = index;
    m_descriptorHeap = &descriptorHeap;

    return true;
}

void Buffer::Shutdown()
{
    if (m_descriptorHeap)
    {
        if (m_descriptorIndex != UINT_MAX)
        {
            m_descriptorHeap->Free(m_descriptorIndex);
        }

        if (m_uavDescriptorIndex != UINT_MAX)
        {
            m_descriptorHeap->Free(m_uavDescriptorIndex);
        }
    }

    if (m_resource)
    {
        m_resource->Release();

        m_resource = nullptr;
    }

    m_meshRange.reset();
    m_resourceState.Reset(D3D12_RESOURCE_STATE_COMMON);
    m_descriptorHeap = nullptr;
    m_descriptorIndex = UINT_MAX;

    m_uavDescriptorIndex = UINT_MAX;
}

D3D12_GPU_VIRTUAL_ADDRESS Buffer::GetGPUAddress() const
{
    if (!m_resource)
    {
        return 0;
    }

    return m_resource->GetGPUVirtualAddress() + GetOffset();
}

std::uint64_t Buffer::GetOffset() const
{
    return m_meshRange ? m_meshRange->GetOffset() : 0;
}

std::uint64_t Buffer::GetSize() const
{
    return m_meshRange ? m_meshRange->GetRequestedBytes() : m_resource->GetDesc().Width;
}

ID3D12Resource* Buffer::GetResource() const
{
    return m_resource;
}

unsigned int Buffer::GetDescriptorIndex() const
{
    return m_descriptorIndex;
}

unsigned int Buffer::GetUAVDescriptorIndex() const
{
    return m_uavDescriptorIndex;
}

D3D12_RESOURCE_STATES Buffer::GetResourceState() const
{
    return m_resourceState.Get();
}

void Buffer::Transition(
    ID3D12GraphicsCommandList* commandList,
    D3D12_RESOURCE_STATES newState)
{
    ENGINE_OBSERVE_TRANSITION(commandList, m_resource, newState);

    if (!commandList || !m_resource || m_resourceState.Get() == newState)
    {
        return;
    }

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = m_resource;

    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

    barrier.Transition.StateBefore = m_resourceState.Get();
    barrier.Transition.StateAfter = newState;

    commandList->ResourceBarrier(1, &barrier);

    m_resourceState.Change(commandList, m_resource) = newState;
}

bool Buffer::PrepareTransition(
    ID3D12GraphicsCommandList* commandList,
    D3D12_RESOURCE_STATES newState,
    D3D12_RESOURCE_BARRIER& barrier)
{
    ENGINE_OBSERVE_TRANSITION(commandList, m_resource, newState);

    if (!m_resource || m_resourceState.Get() == newState)
    {
        return false;
    }

    barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = m_resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = m_resourceState.Get();
    barrier.Transition.StateAfter = newState;
    m_resourceState.Change(commandList, m_resource) = newState;
    return true;
}
