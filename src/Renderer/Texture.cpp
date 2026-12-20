#include "Texture.h"
#include "Debug/FrameResourceObserver.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/MemoryBudget.h"
#include "Renderer/TextureMemoryAllocator.h"
#include "DescriptorHeap.h"
#include "Core/Log.h"

#include <algorithm>
#include <cstring>
#include <climits>
#include <utility>
#include <string>

Texture::Texture(Texture&& other) noexcept
    : m_retained(std::move(other.m_retained)), m_resource(other.m_resource), m_width(other.m_width), m_height(other.m_height), m_srvIndex(other.m_srvIndex),
      m_uavIndex(other.m_uavIndex), m_descriptorHeap(other.m_descriptorHeap),
      m_initialData(std::move(other.m_initialData)), m_format(other.m_format), m_srvFormat(other.m_srvFormat),
      m_activationPending(other.m_activationPending)
{
    other.m_srvFormat = DXGI_FORMAT_UNKNOWN;
    m_subresourceStates.TakeFrom(other.m_subresourceStates, {});
    other.m_activationPending = false;
    other.m_resource = nullptr;
    other.m_width = 0;
    other.m_height = 0;
    other.m_srvIndex = UINT_MAX;

    other.m_uavIndex = UINT_MAX;
    other.m_descriptorHeap = nullptr;
    other.m_format = DXGI_FORMAT_UNKNOWN;
    other.m_initialData.clear();
}

Texture& Texture::operator=(Texture&& other) noexcept
{
    if (this != &other)
    {
        Shutdown();

        m_retained = std::move(other.m_retained);
        m_resource = other.m_resource;
        m_width = other.m_width;
        m_height = other.m_height;

        m_initialData = std::move(other.m_initialData);

        m_srvIndex = other.m_srvIndex;
        m_uavIndex = other.m_uavIndex;
        m_descriptorHeap = other.m_descriptorHeap;
        m_format = other.m_format;
        m_srvFormat = other.m_srvFormat;
        other.m_srvFormat = DXGI_FORMAT_UNKNOWN;
        m_activationPending = other.m_activationPending;

        m_subresourceStates.TakeFrom(other.m_subresourceStates, {});

        other.m_activationPending = false;
        other.m_srvIndex = UINT_MAX;
        other.m_uavIndex = UINT_MAX;
        other.m_descriptorHeap = nullptr;
        other.m_resource = nullptr;

        other.m_width = 0;
        other.m_height = 0;
        other.m_format = DXGI_FORMAT_UNKNOWN;
        other.m_initialData.clear();
    }

    return *this;
}

bool Texture::Initialize(
    ID3D12Device* device,
    const void* data,
    unsigned int width,
    unsigned int height,
    DXGI_FORMAT format,
    size_t bytesPerPixel)
{
    if(m_retained)
    {
        return false; // Existing retained descriptors/allocation are immutable.
    }

    if (!device || !data || width == 0 || height == 0)
    {
        return false;
    }

    if (format == DXGI_FORMAT_UNKNOWN || bytesPerPixel == 0)
    {
        return false;
    }

    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;

    description.Width = width;
    description.Height = height;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;

    description.Format = format;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    D3D12_HEAP_PROPERTIES heapProperties{};
    heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;

    HRESULT result =
        device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &description,
                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_resource));

    if (FAILED(result))
    {
        return false;
    }

    MemoryRegistry::TrackResource(m_resource);
    MemoryBudget::CountCommitted(m_resource, MemoryBudget::Category::Textures);

    m_subresourceStates.Reset(std::vector<D3D12_RESOURCE_STATES>(1, D3D12_RESOURCE_STATE_COPY_DEST));

    m_width = width;

    m_height = height;
    m_format = format;

    m_initialData.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * bytesPerPixel);
    std::memcpy(m_initialData.data(), data, m_initialData.size());

    return true;
}

bool Texture::Initialize(
    ID3D12Device* device,
    unsigned int width,
    unsigned int height,
    unsigned int arraySize,
    unsigned int mipLevels,
    DXGI_FORMAT format,
    D3D12_RESOURCE_FLAGS flags,
    D3D12_RESOURCE_STATES initialState,
    bool trackMemory)
{
    if(m_retained)
    {
        return false; // Existing retained descriptors/allocation are immutable.
    }

    if (!device ||
        width == 0 ||
        height == 0 ||
        arraySize == 0)
    {
        return false;
    }

    if (mipLevels == 0)
    {
        return false;
    }

    if (format == DXGI_FORMAT_UNKNOWN)
    {
        return false;
    }

    D3D12_RESOURCE_DESC description{};

    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = width;

    description.Height = height;
    description.DepthOrArraySize = static_cast<UINT16>(arraySize);
    description.MipLevels = static_cast<UINT16>(mipLevels);
    description.Format = format;

    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    description.Flags = flags;

    D3D12_HEAP_PROPERTIES heapProperties{};
    heapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;

    // Large textures and the renderer's unordered-access textures live in Engine-owned heaps that are never returned to
    // the OS during a session (TextureMemoryAllocator.h); the rest, and everything the allocator declines, are committed
    // resources.
    HRESULT result = TextureMemoryAllocator::CreateTexture(device, description, initialState, &m_resource);
    const bool placed = SUCCEEDED(result);

    if (FAILED(result))
    {
        m_resource = nullptr;
        result = device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &description, initialState,
                                                 nullptr, IID_PPV_ARGS(&m_resource));
    }

    if (FAILED(result))
    {
        m_resource = nullptr;

        if (trackMemory)
        {
            Log::Error("Failed to allocate texture resource. HRESULT: " + std::to_string(result));
        }

        return false;
    }

    if (trackMemory)
    {
        MemoryRegistry::TrackResource(m_resource);
    }

    if (!placed)
    {
        MemoryBudget::CountCommitted(m_resource, flags != D3D12_RESOURCE_FLAG_NONE ? MemoryBudget::Category::RenderTargets :
            MemoryBudget::Category::Textures);
    }

    const unsigned int subresourceCount = arraySize * mipLevels;

    m_subresourceStates.Reset(std::vector<D3D12_RESOURCE_STATES>(subresourceCount, initialState));

    m_width = width;

    m_height = height;
    m_format = format;
    m_initialData.clear();
    m_activationPending = placed;

    return true;
}

void Texture::TrackMemory() const
{
    MemoryRegistry::TrackResource(m_resource);
}

unsigned int Texture::CalculateMipLevels(
    unsigned int width,
    unsigned int height)
{
    if (width == 0 || height == 0)
    {
        return 0;
    }

    unsigned int mipLevels = 1;

    unsigned int largestDimension = width > height ? width : height;

    while (largestDimension > 1)
    {
        largestDimension >>= 1;

        ++mipLevels;
    }

    return mipLevels;
}

bool Texture::InitializeMipmapped(
    ID3D12Device* device,
    unsigned int width,
    unsigned int height,
    unsigned int mipLevels,
    DXGI_FORMAT format)
{
    if(m_retained)
    {
        return false; // Existing retained descriptors/allocation are immutable.
    }

    if (!device || width == 0 || height == 0)
    {
        return false;
    }

    const unsigned int maximumMipLevels = CalculateMipLevels(width, height);

    if (mipLevels == 0 || mipLevels > maximumMipLevels)
    {
        return false;
    }

    return Initialize(device, width, height, 1, mipLevels, format, D3D12_RESOURCE_FLAG_NONE,
                      D3D12_RESOURCE_STATE_COPY_DEST);
}

void Texture::Shutdown()
{
    if(m_retained)
    {
        // Aliases below are non-owning once Retain() has established the lease.
        // Slot/desired leases keep both allocation and descriptors alive after catalog shutdown.
        m_resource = nullptr;
        m_srvIndex = UINT_MAX;
        m_uavIndex = UINT_MAX;
        m_retained.reset();
    }
    else
    {
        if(m_descriptorHeap && m_srvIndex != UINT_MAX)
        {
            m_descriptorHeap->Free(m_srvIndex);
        }

        if(m_descriptorHeap && m_uavIndex != UINT_MAX)
        {
            m_descriptorHeap->Free(m_uavIndex);
        }

        if(m_resource)
        {
            m_resource->Release();
        }

        m_resource = nullptr;
        m_uavIndex = UINT_MAX;
    }

    m_subresourceStates.Reset({});
    m_activationPending = false;
    m_srvIndex = UINT_MAX;
    m_descriptorHeap = nullptr;
    m_width = 0;

    m_height = 0;
    m_format = DXGI_FORMAT_UNKNOWN;
    m_srvFormat = DXGI_FORMAT_UNKNOWN;
    m_initialData.clear();
}

void Texture::Transition(

    ID3D12GraphicsCommandList* commandList,
    D3D12_RESOURCE_STATES newState)
{
    ENGINE_OBSERVE_TRANSITION(commandList, m_resource, newState);

    if (!m_resource || !commandList)
    {
        return;
    }

    const std::vector<D3D12_RESOURCE_STATES>& states = m_subresourceStates.Get();
    const std::size_t subresources = states.size();

    // Optimization sweep t2-01: the geometry pass asks for every material texture's state per draw (tens of thousands of
    // requests a frame on dense scenes), and nearly all are already in it. With no activation pending and every subresource
    // in the requested state, the per-subresource requests below would record nothing and change nothing.
    if (!m_activationPending && std::all_of(states.begin(), states.end(),
        [newState](D3D12_RESOURCE_STATES state) { return state == newState; }))
    {
        return;
    }

    for (unsigned int subresource = 0; subresource < subresources; ++subresource)
    {
        Transition(commandList, newState, subresource);
    }
}

void Texture::Transition(

    ID3D12GraphicsCommandList* commandList,
    D3D12_RESOURCE_STATES newState,
    unsigned int subresource)
{
    ENGINE_OBSERVE_TRANSITION(commandList, m_resource, newState);

    if (!m_resource || !commandList || subresource >= m_subresourceStates.Get().size())
    {

        return;
    }

    const D3D12_RESOURCE_STATES currentState = m_subresourceStates.Get()[subresource];

    // A placed texture's first transition precedes its first use: activate it first if no one did (every subresource is
    // still in its creation state).
    if (m_activationPending)
    {
        m_activationPending = false;
        TextureMemoryAllocator::RecordActivation(commandList, m_resource, currentState);
    }

    if (currentState == newState)
    {
        return;
    }

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;

    barrier.Transition.pResource = m_resource;

    barrier.Transition.Subresource = subresource;

    barrier.Transition.StateBefore = currentState;

    barrier.Transition.StateAfter = newState;

    commandList->ResourceBarrier(1, &barrier);

    m_subresourceStates.Change(commandList, m_resource)[subresource] = newState;
}

bool Texture::CreateSRV(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap,
    DXGI_FORMAT format)
{
    if(m_retained)
    {
        return false; // Existing retained descriptors/allocation are immutable.
    }

    if (!device || !m_resource)
    {
        return false;
    }

    unsigned int descriptorIndex = descriptorHeap.Allocate();

    if (descriptorIndex == UINT_MAX)
    {
        return false;
    }

    m_descriptorHeap = &descriptorHeap;

    D3D12_SHADER_RESOURCE_VIEW_DESC description{};
    description.Format = format == DXGI_FORMAT_UNKNOWN ? m_resource->GetDesc().Format : format;

    description.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    description.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

    description.Texture2D.MipLevels = m_resource->GetDesc().MipLevels;

    device->CreateShaderResourceView(m_resource, &description, descriptorHeap.GetCPUHandle(descriptorIndex));

    m_srvIndex = descriptorIndex;
    m_srvFormat = description.Format;

    return true;
}

bool Texture::CreateCubeSRV(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap)
{
    if(m_retained)
    {
        return false; // Existing retained descriptors/allocation are immutable.
    }

    if (!device || !m_resource)
    {
        return false;
    }

    D3D12_RESOURCE_DESC resourceDescription = m_resource->GetDesc();

    if (resourceDescription.DepthOrArraySize != 6)
    {
        return false;
    }

    unsigned int descriptorIndex = descriptorHeap.Allocate();

    if (descriptorIndex == UINT_MAX)
    {
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC description{};

    description.Format = resourceDescription.Format;
    description.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;

    description.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    description.TextureCube.MostDetailedMip = 0;
    description.TextureCube.MipLevels = resourceDescription.MipLevels;

    description.TextureCube.ResourceMinLODClamp = 0.0f;

    device->CreateShaderResourceView(m_resource, &description, descriptorHeap.GetCPUHandle(descriptorIndex));

    m_descriptorHeap = &descriptorHeap;
    m_srvIndex = descriptorIndex;

    return true;
}

void Texture::SetInitialData(
    const void* data,
    size_t dataSize)
{
    if (!data || dataSize == 0)
    {
        m_initialData.clear();
        return;
    }

    m_initialData.resize(dataSize);

    std::memcpy(m_initialData.data(), data, dataSize);
}

bool Texture::CreateUAV(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap)
{
    if(m_retained)
    {
        return false; // Existing retained descriptors/allocation are immutable.
    }

    if (!device || !m_resource)
    {
        return false;
    }

    if (m_uavIndex != UINT_MAX)
    {
        return false;
    }

    const D3D12_RESOURCE_DESC resourceDescription = m_resource->GetDesc();

    if ((resourceDescription.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0)
    {
        return false;
    }

    const unsigned int descriptorIndex = descriptorHeap.Allocate();

    if (descriptorIndex == UINT_MAX)
    {
        return false;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC description{};

    description.Format = resourceDescription.Format;
    description.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    description.Texture2D.MipSlice = 0;
    description.Texture2D.PlaneSlice = 0;

    device->CreateUnorderedAccessView(m_resource, nullptr, &description, descriptorHeap.GetCPUHandle(descriptorIndex));

    m_descriptorHeap = &descriptorHeap;
    m_uavIndex = descriptorIndex;

    return true;
}

unsigned int Texture::GetUAVIndex() const
{
    return m_uavIndex;
}

ID3D12Resource* Texture::GetResource() const
{
    return m_resource;
}

const void* Texture::GetInitialData() const
{
    return m_initialData.data();
}

size_t Texture::GetInitialDataSize() const
{
    return m_initialData.size();
}

unsigned int Texture::GetDescriptorIndex() const
{
    return m_srvIndex;
}

D3D12_RESOURCE_STATES Texture::GetSubresourceState(unsigned int subresource) const
{
    const auto& states = m_subresourceStates.Get();

    if (subresource >= states.size())
    {
        return D3D12_RESOURCE_STATE_COMMON;
    }

    return states[subresource];
}

Texture::RetainedAllocation::~RetainedAllocation()
{
    if(m_heap && m_srvIndex != UINT_MAX)
    {
        m_heap->Free(m_srvIndex);
    }

    if(m_heap && m_uavIndex != UINT_MAX)
    {
        m_heap->Free(m_uavIndex);
    }

    if(m_resource)
    {
        m_resource->Release();
    }
}

Texture::Dependency Texture::Retain()
{
    if(!m_resource || !m_descriptorHeap || m_srvIndex == UINT_MAX)
    {
        return {};
    }

    if(!m_retained)
    {
        auto retained = std::make_shared<RetainedAllocation>();
        retained->m_resource = m_resource;
        retained->m_heap = m_descriptorHeap;
        retained->m_srvIndex = m_srvIndex;

        retained->m_uavIndex = m_uavIndex;
        m_retained = std::move(retained);
    }

    return m_retained;
}
