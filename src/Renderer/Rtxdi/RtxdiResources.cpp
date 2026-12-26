#include "Renderer/Rtxdi/RtxdiResources.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/UploadBuffer.h"
#include "Core/Log.h"

#include "Rtxdi/RtxdiUtils.h"

#include <algorithm>
#include <cstring>
#include <string>

bool RtxdiResources::Initialize(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap,
    unsigned int width,
    unsigned int height)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);

    Shutdown();

    if(!device || width == 0 || height == 0)
    {
        return false;
    }

    rtxdi::ReSTIRDIStaticParameters staticParameters;
    staticParameters.NeighborOffsetCount = NeighborOffsetCount;
    staticParameters.RenderWidth = width;
    staticParameters.RenderHeight = height;
    staticParameters.CheckerboardSamplingMode = rtxdi::CheckerboardMode::Off;
    m_context.emplace(staticParameters);

    // The SDK's own pitch; ReservoirArrayElements must agree, since the shaders address with these values.
    const RTXDI_ReservoirBufferParameters parameters = m_context->GetReservoirBufferParameters();
    const std::uint64_t arrayElements = ReservoirArrayElements(width, height);

    if(parameters.reservoirArrayPitch != arrayElements)
    {
        Log::Error("RTXDI reservoir pitch differs from Engine's sizing; ReSTIR DI resources not created.");
        Shutdown();
        return false;
    }

    const std::uint64_t elements = arrayElements * ReservoirArrayCount;
    m_descriptorHeap = &descriptorHeap;

    if(!m_reservoirs.InitializeGPUWritable(device, static_cast<size_t>(elements * ReservoirStride)) ||
        !CreateReservoirUAV(device, descriptorHeap, elements) || !CreateNeighborOffsets(device, descriptorHeap) ||
        !m_lightData.InitializeGPUWritable(device, RtxdiLightDataLayout::InitialBytes) ||
        !m_lightData.CreateRawSRV(device, descriptorHeap))
    {
        Log::Error("Failed to create the RTXDI reservoir buffer, neighbor offsets or light data.");
        Shutdown();
        return false;
    }

    m_reservoirs.GetResource()->SetName(L"RTXDI DI Reservoirs");
    m_lightData.GetResource()->SetName(L"RTXDI Light Data");
    m_lightDataCapacityBytes = RtxdiLightDataLayout::InitialBytes;

    m_width = width;
    m_height = height;
    m_initialized = true;
    return true;
}

bool RtxdiResources::Resize(
    ID3D12Device* device,
    DescriptorHeap& descriptorHeap,
    unsigned int width,
    unsigned int height)
{
    if(!m_initialized)
    {
        return true;
    }

    return Initialize(device, descriptorHeap, width, height);
}

void RtxdiResources::Shutdown()
{
    InvalidateHistory();

    if(m_descriptorHeap && m_reservoirUAVIndex != UINT_MAX)
    {
        m_descriptorHeap->Free(m_reservoirUAVIndex);
    }

    if(m_descriptorHeap && m_giReservoirUAVIndex != UINT_MAX)
    {
        m_descriptorHeap->Free(m_giReservoirUAVIndex);
    }

    m_giReservoirUAVIndex = UINT_MAX;
    m_giReservoirs.Shutdown();

    if(m_descriptorHeap && m_neighborOffsetsSRVIndex != UINT_MAX)
    {
        m_descriptorHeap->Free(m_neighborOffsetsSRVIndex);
    }

    if(m_neighborOffsets)
    {
        m_neighborOffsets->Release();
        m_neighborOffsets = nullptr;
    }

    m_descriptorHeap = nullptr;
    m_reservoirUAVIndex = UINT_MAX;
    m_neighborOffsetsSRVIndex = UINT_MAX;
    m_reservoirs.Shutdown();
    m_lightData.Shutdown();
    m_lightDataCapacityBytes = 0;

    for(RetiredLightData& retired : m_retiredLightData)
    {
        retired.buffer.Shutdown();
    }

    m_retiredLightData.clear();
    m_context.reset();
    m_frameIndex = 0;
    m_lastFrameUsedHistory = false;

    m_width = 0;
    m_height = 0;
    m_initialized = false;
}

bool RtxdiResources::BeginFrame(const RtxdiLightSet& lights, const RtxdiHistorySignature& signature,
    bool previousSurfacesAvailable, const RtxdiHistoryPolicy& policy, RtxdiFrame& frame)
{
    m_pending.reset();
    m_lastFrameUsedHistory = false;
    m_lastHistoryDecision = RtxdiHistoryDecision::NoCommittedFrame;

    if(!m_initialized)
    {
        return false;
    }

    // Always derived from the committed context, so an abandoned recording never advances the rotation.
    PendingFrame pending{*m_context, signature};
    pending.context.SetFrameIndex(m_frameIndex + 1);

    // Previous reservoirs are reusable only against the same geometry and materials, and only when the previous surfaces
    // they were computed on can be reconstructed. Moved instances keep history unless the conservative policy is chosen.
    const RtxdiHistorySignature& committed = m_committedSignature;
    RtxdiHistoryDecision decision = RtxdiHistoryDecision::Reused;

    if(!m_historyValid)
    {
        decision = RtxdiHistoryDecision::NoCommittedFrame;
    }
    else if(!previousSurfacesAvailable)
    {
        decision = RtxdiHistoryDecision::PreviousSurfacesUnavailable;
    }
    else if(committed.sceneResourceLifetime != signature.sceneResourceLifetime)
    {
        decision = RtxdiHistoryDecision::SceneResources;
    }
    else if(!policy.preserveThroughGeometry && committed.topLevelAddress != signature.topLevelAddress)
    {
        decision = RtxdiHistoryDecision::TopLevel;
    }
    else if(signature.topLevelGeometry == 0 ||
        (!policy.preserveThroughGeometry && committed.topLevelGeometry != signature.topLevelGeometry))
    {
        decision = RtxdiHistoryDecision::Geometry;
    }
    else if(committed.materialRevision != signature.materialRevision)
    {
        decision = RtxdiHistoryDecision::Material;
    }
    else if(!policy.preserveThroughTransforms && committed.topLevelRecording != signature.topLevelRecording)
    {
        decision = RtxdiHistoryDecision::Transforms;
    }

    const bool historyUsable = decision == RtxdiHistoryDecision::Reused;
    m_lastHistoryDecision = decision;

    RtxdiFrame candidate;
    candidate.reservoirBufferParameters = pending.context.GetReservoirBufferParameters();
    candidate.runtimeParameters = pending.context.GetRuntimeParams();
    candidate.lightBufferParameters = lights.bufferParameters;
    candidate.giRandomNumber = rtxdi::JenkinsHash(candidate.runtimeParameters.frameIndex);
    candidate.historyValid = historyUsable;
    candidate.lightRecords = lights.records;

    m_pending.emplace(std::move(pending));
    m_lastFrameUsedHistory = historyUsable;
    frame = std::move(candidate);
    return true;
}

bool RtxdiResources::RecordLightData(ID3D12Device* device, ID3D12GraphicsCommandList* commandList, UploadBuffer& upload,
    const RtxdiFrame& frame, std::uint64_t lastSubmittedFence, std::uint64_t completedFence)
{
    if(!m_initialized || !device || !commandList)
    {
        return false;
    }

    ReleaseCompletedLightData(completedFence);

    // Many-light M3: the size is computed in 64 bits and checked before it is narrowed or allocated.
    // An empty frame still writes one word, so every frame records the same copy.
    const std::uint32_t emptyFrame = 0;
    const std::uint64_t recordBytes = RtxdiLightDataLayout::Bytes(frame.lightRecords.size());
    const std::uint64_t neededBytes = (std::max)(recordBytes, std::uint64_t{sizeof(emptyFrame)});
    std::string growthError;

    if(!GrowLightData(device, neededBytes, lastSubmittedFence, growthError))
    {
        Log::Error(growthError);
        return false;
    }

    const void* const records = recordBytes != 0 ? static_cast<const void*>(frame.lightRecords.data()) : &emptyFrame;
    UploadLocation source;

    if(upload.Allocate(records, static_cast<std::size_t>(neededBytes), 16, source) == 0)
    {
        return false;
    }

    m_lightData.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    commandList->CopyBufferRegion(m_lightData.GetResource(), 0, source.resource, source.offset, neededBytes);
    m_lightData.Transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    m_lightDataRecords = frame.lightRecords.size();
    return true;
}

bool RtxdiResources::RecordLightDataPatch(ID3D12GraphicsCommandList* commandList, ID3D12Resource* source, std::uint64_t sourceOffset,
    std::uint32_t firstLight, std::uint32_t count)
{
    if(!m_initialized || commandList == nullptr || source == nullptr || count == 0 || m_lightData.GetResource() == nullptr ||
        std::uint64_t{firstLight} + count > m_lightDataRecords)
    {
        return false;
    }

    m_lightData.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    commandList->CopyBufferRegion(m_lightData.GetResource(), RtxdiLightDataLayout::Bytes(firstLight), source, sourceOffset,
        RtxdiLightDataLayout::Bytes(count));
    m_lightData.Transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return true;
}

bool RtxdiResources::ReserveLightData(ID3D12Device* device, std::size_t lightCount, std::uint64_t lastSubmittedFence,
    std::uint64_t completedFence, std::string& error)
{
    if(!m_initialized || !device)
    {
        error = "RTXDI resources are not allocated.";
        return false;
    }

    ReleaseCompletedLightData(completedFence);
    const std::uint64_t neededBytes = (std::max)(RtxdiLightDataLayout::Bytes(lightCount), std::uint64_t{4});
    return GrowLightData(device, neededBytes, lastSubmittedFence, error);
}

void RtxdiResources::ReleaseCompletedLightData(std::uint64_t completedFence)
{
    // Retired light data buffers whose last possible reader has completed.
    std::erase_if(m_retiredLightData,
        [&](RetiredLightData& retired)
        {
            if(retired.submissionFence > completedFence)
            {
                return false;
            }

            retired.buffer.Shutdown();
            return true;
        });
}

bool RtxdiResources::GrowLightData(ID3D12Device* device, std::uint64_t neededBytes, std::uint64_t lastSubmittedFence,
    std::string& error)
{
    if(neededBytes <= m_lightDataCapacityBytes)
    {
        return true;
    }

    // Shaders address the light data with 32-bit byte offsets.
    if(neededBytes > RtxdiLightDataLayout::MaximumBytes)
    {
        error = "The RTXDI light data would need " + std::to_string(neededBytes) + " bytes, above the 32-bit addressable " +
            std::to_string(RtxdiLightDataLayout::MaximumBytes) + ".";
        return false;
    }

    // Many-light M2: the light data grows with the light count (doubling, at least the need); submitted frames may still
    // read the current buffer through its descriptor, so it is retired, not released.
    std::uint64_t capacity = (std::max)(m_lightDataCapacityBytes, std::uint64_t{RtxdiLightDataLayout::InitialBytes});

    while(capacity < neededBytes)
    {
        capacity *= 2;
    }

    const bool refusedForTesting = m_lightDataCapacityLimitForTesting && capacity > *m_lightDataCapacityLimitForTesting;
    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);
    Buffer grown;

    if(refusedForTesting || capacity > RtxdiLightDataLayout::MaximumBytes ||
        !grown.InitializeGPUWritable(device, static_cast<size_t>(capacity)) || !m_descriptorHeap ||
        !grown.CreateRawSRV(device, *m_descriptorHeap))
    {
        grown.Shutdown();
        error = "Failed to grow the RTXDI light data to " + std::to_string(capacity) + " bytes" +
            (refusedForTesting ? " (refused by the test capacity limit)." : ".");
        return false;
    }

    grown.GetResource()->SetName(L"RTXDI Light Data");
    m_retiredLightData.push_back(RetiredLightData{std::move(m_lightData), lastSubmittedFence});
    m_lightData = std::move(grown);
    m_lightDataCapacityBytes = capacity;
    return true;
}

void RtxdiResources::CommitFrame()
{
    if(!m_pending)
    {
        return;
    }

    m_context = m_pending->context;
    m_frameIndex = m_context->GetFrameIndex();
    m_committedSignature = m_pending->signature;
    m_historyValid = true;
    m_pending.reset();
}

void RtxdiResources::AbandonFrame()
{
    m_pending.reset();
}

void RtxdiResources::InvalidateHistory()
{
    m_pending.reset();
    m_committedSignature = {};
    m_historyValid = false;
}

std::uint64_t RtxdiResources::GetResourceBytes() const noexcept
{
    if(!m_initialized)
    {
        return 0;
    }

    const std::uint64_t reservoirBytes = ReservoirArrayElements(m_width, m_height) * ReservoirArrayCount *
        ReservoirStride;
    const std::uint64_t giBytes = m_giReservoirUAVIndex != UINT_MAX ?
        ReservoirArrayElements(m_width, m_height) * GIReservoirArrayCount * GIReservoirStride : 0;
    return reservoirBytes + giBytes + NeighborOffsetCount * 2 + m_lightDataCapacityBytes;
}

unsigned int RtxdiResources::EnsureGIReservoirs(ID3D12Device* device)
{
    if(m_giReservoirUAVIndex != UINT_MAX)
    {
        return m_giReservoirUAVIndex;
    }

    if(!m_initialized || !m_descriptorHeap || !device)
    {
        return UINT_MAX;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);
    const std::uint64_t elements = ReservoirArrayElements(m_width, m_height) * GIReservoirArrayCount;

    if(elements > UINT_MAX || !m_giReservoirs.InitializeGPUWritable(device, static_cast<size_t>(elements * GIReservoirStride)))
    {
        return UINT_MAX;
    }

    const unsigned int index = m_descriptorHeap->Allocate();

    if(index == UINT_MAX)
    {
        m_giReservoirs.Shutdown();
        return UINT_MAX;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC description{};
    description.Format = DXGI_FORMAT_UNKNOWN;
    description.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    description.Buffer.FirstElement = 0;
    description.Buffer.NumElements = static_cast<UINT>(elements);
    description.Buffer.StructureByteStride = GIReservoirStride;
    description.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
    device->CreateUnorderedAccessView(m_giReservoirs.GetResource(), nullptr, &description,
        m_descriptorHeap->GetCPUHandle(index));
    m_giReservoirs.GetResource()->SetName(L"RTXDI GI Reservoirs (hybrid)");
    m_giReservoirUAVIndex = index;
    return index;
}

std::uint64_t RtxdiResources::ReservoirArrayElements(unsigned int width, unsigned int height)
{
    // RTXDI_RESERVOIR_BLOCK_SIZE square blocks, rows of whole blocks (RtxdiUtils.cpp).
    constexpr std::uint64_t blockSize = RTXDI_RESERVOIR_BLOCK_SIZE;
    const std::uint64_t blocksWide = (width + blockSize - 1) / blockSize;
    const std::uint64_t blocksHigh = (height + blockSize - 1) / blockSize;
    return blocksWide * blocksHigh * blockSize * blockSize;
}

bool RtxdiResources::CreateReservoirUAV(ID3D12Device* device, DescriptorHeap& descriptorHeap,
    std::uint64_t elements)
{
    if(elements > UINT_MAX)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);

    // Buffer offers raw views only; RTXDI_LIGHT_RESERVOIR_BUFFER is a structured buffer.
    const unsigned int index = descriptorHeap.Allocate();

    if(index == UINT_MAX)
    {
        return false;
    }

    D3D12_UNORDERED_ACCESS_VIEW_DESC description{};
    description.Format = DXGI_FORMAT_UNKNOWN;
    description.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    description.Buffer.FirstElement = 0;
    description.Buffer.NumElements = static_cast<UINT>(elements);
    description.Buffer.StructureByteStride = ReservoirStride;
    description.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
    device->CreateUnorderedAccessView(m_reservoirs.GetResource(), nullptr, &description,
        descriptorHeap.GetCPUHandle(index));

    m_reservoirUAVIndex = index;
    return true;
}

bool RtxdiResources::CreateNeighborOffsets(ID3D12Device* device, DescriptorHeap& descriptorHeap)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::PathTracing);

    // Immutable lookup table, written once through an upload heap: no commands, no upload submission, no wait.
    std::vector<std::uint8_t> offsets(NeighborOffsetCount * 2);
    rtxdi::FillNeighborOffsetBuffer(offsets.data(), NeighborOffsetCount);

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = offsets.size();
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    if(FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&m_neighborOffsets))))
    {
        return false;
    }

    MemoryRegistry::TrackResource(m_neighborOffsets);

    void* mapped = nullptr;
    const D3D12_RANGE readRange{0, 0};

    if(FAILED(m_neighborOffsets->Map(0, &readRange, &mapped)))
    {
        return false;
    }

    std::memcpy(mapped, offsets.data(), offsets.size());
    m_neighborOffsets->Unmap(0, nullptr);
    m_neighborOffsets->SetName(L"RTXDI Neighbor Offsets");

    const unsigned int index = descriptorHeap.Allocate();

    if(index == UINT_MAX)
    {
        return false;
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R8G8_SNORM;
    view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Buffer.NumElements = NeighborOffsetCount;
    device->CreateShaderResourceView(m_neighborOffsets, &view, descriptorHeap.GetCPUHandle(index));

    m_neighborOffsetsSRVIndex = index;
    return true;
}
