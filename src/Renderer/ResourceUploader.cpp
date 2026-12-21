#include "ResourceUploader.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/TextureMemoryAllocator.h"
#include "Debug/StreamingTelemetry.h"
#include "Core/Log.h"
#include "Renderer/LoggedWait.h"
#include "GraphicsDevice.h"

#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <string>
#include <limits>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

namespace
{
    // S0.0 diagnostics: one upload call, its whole duration, and whether it ran off the Engine thread.
    struct UploadCallTelemetry
    {
        StreamingTelemetry::Scope total{StreamingTelemetry::Metric::UploadTotalNs, StreamingTelemetry::Metric::UploadCalls};

        UploadCallTelemetry()
        {
            if(StreamingTelemetry::Enabled() && !StreamingTelemetry::IsMainThread())
            {
                StreamingTelemetry::Add(StreamingTelemetry::Metric::UploadCallsOffMainThread, 1);
            }
        }
    };

    [[noreturn]] void FailUploadSynchronization(ID3D12Device* device, const std::string& message)
    {
        Log::Error(message);
        Log::Error("Upload device removal HRESULT: " + std::to_string(device->GetDeviceRemovedReason()));
        GraphicsDevice::ReportDeviceRemovedData(device, "ResourceUploader::FailUploadSynchronization");
        Log::Error("Upload work may still be in flight; aborting without staging release or resource teardown.");
        std::abort();
    }
}

bool ResourceUploader::Initialize(ID3D12Device* device)
{
    if (!device)
    {
        return false;
    }

    m_device = device;

    D3D12_COMMAND_QUEUE_DESC queueDescription{};

    queueDescription.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;

    HRESULT result = m_device->CreateCommandQueue(&queueDescription, IID_PPV_ARGS(&m_commandQueue));

    if (FAILED(result))
    {
        return false;
    }

    result = m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_commandAllocator));

    if (FAILED(result))
    {
        return false;
    }

    result = m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_commandAllocator, nullptr,
                                         IID_PPV_ARGS(&m_commandList));

    if (FAILED(result))
    {
        return false;
    }

    result = m_commandList->Close();

    if (FAILED(result))
    {
        Log::Error("Failed to close initial upload command list. HRESULT: " + std::to_string(result));
        return false;
    }

    result = m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence));

    if (FAILED(result))
    {
        return false;
    }

    m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    if (!m_fenceEvent)
    {
        return false;
    }

    return true;
}

void ResourceUploader::Shutdown()
{
    // Submitted uploads complete synchronously or abort before reaching teardown.

    if (m_fenceEvent)
    {
        CloseHandle(static_cast<HANDLE>(m_fenceEvent));

        m_fenceEvent = nullptr;
    }

    if (m_fence)
    {
        m_fence->Release();
        m_fence = nullptr;
    }

    if (m_commandList)
    {
        m_commandList->Release();
        m_commandList = nullptr;
    }

    if (m_commandAllocator)
    {
        m_commandAllocator->Release();
        m_commandAllocator = nullptr;
    }

    if (m_commandQueue)
    {
        m_commandQueue->Release();
        m_commandQueue = nullptr;
    }

    m_device = nullptr;

    m_fenceValue = 0;
}

ResourceUploader::~ResourceUploader()
{
    Shutdown();
}

bool ResourceUploader::UploadTexture(

    ID3D12Resource* destination,
    const void* data,
    size_t dataSize)
{
    const UploadCallTelemetry telemetry;

    if (!m_device ||
        !m_commandQueue ||
        !m_commandAllocator ||
        !m_commandList)
    {
        return false;
    }

    if (!m_fence ||
        !m_fenceEvent ||
        !destination ||
        !data)
    {
        return false;
    }

    if (dataSize == 0)
    {
        return false;
    }

    const D3D12_RESOURCE_DESC destinationDescription = destination->GetDesc();

    UINT64 uploadSize = 0;

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};

    UINT numRows = 0;

    UINT64 rowSize = 0;

    m_device->GetCopyableFootprints(&destinationDescription, 0, 1, 0, &footprint, &numRows, &rowSize, &uploadSize);

    if (uploadSize == 0)
    {
        return false;
    }

    // AIR.4F F4.1: a 3D texture's slices follow each other, numRows rows apart; 2D textures have one slice.
    const UINT depth = footprint.Footprint.Depth;

    if (dataSize < rowSize * numRows * depth)
    {
        return false;
    }

    ID3D12Resource* uploadBuffer = nullptr;

    D3D12_HEAP_PROPERTIES heapProperties{};

    heapProperties.Type = D3D12_HEAP_TYPE_UPLOAD;

    D3D12_RESOURCE_DESC bufferDescription{};

    bufferDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDescription.Width = uploadSize;
    bufferDescription.Height = 1;
    bufferDescription.DepthOrArraySize = 1;

    bufferDescription.MipLevels = 1;
    bufferDescription.SampleDesc.Count = 1;
    bufferDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    HRESULT result = S_OK;

    {
        // S0.0 diagnostics: the per-upload staging allocation and its size.
        const StreamingTelemetry::Scope stagingTiming(StreamingTelemetry::Metric::UploadStagingCreateNs);
        StreamingTelemetry::Add(StreamingTelemetry::Metric::UploadBytes, bufferDescription.Width);
        result = m_device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &bufferDescription,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&uploadBuffer));
    }

    if (FAILED(result))
    {
        return false;
    }

    MemoryRegistry::TrackResource(uploadBuffer, MemoryCategory::UploadReadback);

    void* mappedData = nullptr;

    result = uploadBuffer->Map(0, nullptr, &mappedData);

    if (FAILED(result))
    {
        uploadBuffer->Release();
        return false;
    }

    unsigned char* destinationData = static_cast<unsigned char*>(mappedData);

    const unsigned char* sourceData = static_cast<const unsigned char*>(data);

    for (UINT row = 0; row < numRows * depth; ++row)
    {
        std::memcpy(destinationData + footprint.Offset + static_cast<size_t>(row) * footprint.Footprint.RowPitch,
                    sourceData + static_cast<size_t>(row) * rowSize, static_cast<size_t>(rowSize));
    }

    uploadBuffer->Unmap(0, nullptr);

    result = m_commandAllocator->Reset();

    if (FAILED(result))
    {
        Log::Error("Failed to reset texture upload allocator. HRESULT: " + std::to_string(result));

        uploadBuffer->Release();
        return false;
    }

    result = m_commandList->Reset(m_commandAllocator, nullptr);

    if (FAILED(result))
    {
        Log::Error("Failed to reset texture upload command list. HRESULT: " + std::to_string(result));
        uploadBuffer->Release();

        return false;
    }

    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = uploadBuffer;
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint = footprint;

    D3D12_TEXTURE_COPY_LOCATION destinationLocation{};

    destinationLocation.pResource = destination;
    destinationLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destinationLocation.SubresourceIndex = 0;

    TextureMemoryAllocator::RecordActivation(m_commandList, destination, D3D12_RESOURCE_STATE_COPY_DEST);
    m_commandList->CopyTextureRegion(&destinationLocation, 0, 0, 0, &source, nullptr);

    return FinishUpload(uploadBuffer);
}

bool ResourceUploader::UploadTexture(
    ID3D12Resource* destination,
    const TextureSubresourceData* subresources,
    unsigned int subresourceCount)
{
    const UploadCallTelemetry telemetry;

    if (!m_device ||
        !m_commandQueue ||
        !m_commandAllocator ||
        !m_commandList)
    {
        return false;
    }

    if (!m_fence ||
        !m_fenceEvent ||
        !destination ||
        !subresources)
    {
        return false;
    }

    if (subresourceCount == 0)
    {
        return false;
    }

    const D3D12_RESOURCE_DESC description = destination->GetDesc();

    if (description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || description.SampleDesc.Count != 1)
    {
        return false;
    }

    const unsigned int totalSubresources =

        static_cast<unsigned int>(description.MipLevels) * static_cast<unsigned int>(description.DepthOrArraySize);

    if (subresourceCount > totalSubresources)
    {
        return false;
    }

    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(subresourceCount);

    std::vector<UINT> rowCounts(subresourceCount);

    std::vector<UINT64> rowSizes(subresourceCount);

    UINT64 uploadSize = 0;

    m_device->GetCopyableFootprints(&description, 0, subresourceCount, 0, footprints.data(), rowCounts.data(),
                                    rowSizes.data(), &uploadSize);

    if (uploadSize == 0 || uploadSize > (std::numeric_limits<size_t>::max)())
    {
        return false;
    }

    for (unsigned int index = 0; index < subresourceCount; ++index)
    {
        const TextureSubresourceData& source = subresources[index];

        const UINT64 rowSize = rowSizes[index];
        const UINT rowCount = rowCounts[index];

        if (!source.data || rowSize == 0 || rowCount == 0 || source.rowPitch < rowSize)
        {
            return false;
        }

        const UINT64 requiredSize = static_cast<UINT64>(rowCount - 1) * source.rowPitch + rowSize;

        if (source.slicePitch < requiredSize)
        {
            return false;
        }

        const UINT64 destinationEnd = footprints[index].Offset +
                                      static_cast<UINT64>(rowCount - 1) * footprints[index].Footprint.RowPitch +

                                      rowSize;

        if (destinationEnd > uploadSize)
        {
            return false;
        }
    }

    D3D12_HEAP_PROPERTIES heapProperties{};
    heapProperties.Type = D3D12_HEAP_TYPE_UPLOAD;

    D3D12_RESOURCE_DESC bufferDescription{};
    bufferDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;

    bufferDescription.Width = uploadSize;
    bufferDescription.Height = 1;

    bufferDescription.DepthOrArraySize = 1;

    bufferDescription.MipLevels = 1;
    bufferDescription.SampleDesc.Count = 1;
    bufferDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ID3D12Resource* uploadBuffer = nullptr;

    HRESULT result = S_OK;

    {
        // S0.0 diagnostics: the per-upload staging allocation and its size.
        const StreamingTelemetry::Scope stagingTiming(StreamingTelemetry::Metric::UploadStagingCreateNs);
        StreamingTelemetry::Add(StreamingTelemetry::Metric::UploadBytes, bufferDescription.Width);
        result = m_device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &bufferDescription,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&uploadBuffer));
    }

    if (FAILED(result))
    {
        return false;
    }

    MemoryRegistry::TrackResource(uploadBuffer, MemoryCategory::UploadReadback);

    void* mappedData = nullptr;

    result = uploadBuffer->Map(0, nullptr, &mappedData);

    if (FAILED(result))
    {
        uploadBuffer->Release();
        return false;
    }

    unsigned char* destinationBytes = static_cast<unsigned char*>(mappedData);

    for (unsigned int index = 0; index < subresourceCount; ++index)
    {
        const TextureSubresourceData& source = subresources[index];

        const unsigned char* sourceBytes = static_cast<const unsigned char*>(source.data);

        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint = footprints[index];

        for (UINT row = 0; row < rowCounts[index]; ++row)
        {
            const size_t sourceOffset = static_cast<size_t>(row) * source.rowPitch;
            const size_t destinationOffset =
                static_cast<size_t>(footprint.Offset) + static_cast<size_t>(row) * footprint.Footprint.RowPitch;

            std::memcpy(destinationBytes + destinationOffset, sourceBytes + sourceOffset,
                        static_cast<size_t>(rowSizes[index]));
        }
    }

    uploadBuffer->Unmap(0, nullptr);

    result = m_commandAllocator->Reset();

    if (FAILED(result))
    {
        uploadBuffer->Release();
        return false;
    }

    result = m_commandList->Reset(m_commandAllocator, nullptr);

    if (FAILED(result))
    {
        uploadBuffer->Release();
        return false;
    }

    // A placed texture is activated before the copies that initialize it (TextureMemoryAllocator.h).
    TextureMemoryAllocator::RecordActivation(m_commandList, destination, D3D12_RESOURCE_STATE_COPY_DEST);

    for (unsigned int index = 0; index < subresourceCount; ++index)
    {
        D3D12_TEXTURE_COPY_LOCATION sourceLocation{};
        sourceLocation.pResource = uploadBuffer;
        sourceLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;

        sourceLocation.PlacedFootprint = footprints[index];

        D3D12_TEXTURE_COPY_LOCATION destinationLocation{};

        destinationLocation.pResource = destination;

        destinationLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destinationLocation.SubresourceIndex = index;

        m_commandList->CopyTextureRegion(&destinationLocation, 0, 0, 0, &sourceLocation, nullptr);
    }

    return FinishUpload(uploadBuffer);
}

bool ResourceUploader::FinishUpload(ID3D12Resource* uploadBuffer)
{
    HRESULT result = m_commandList->Close();

    if (FAILED(result))
    {
        Log::Error("Failed to close upload command list before submission. HRESULT: " + std::to_string(result));
        uploadBuffer->Release();
        return false;
    }

    ID3D12CommandList* commandLists[] = {m_commandList};

    m_commandQueue->ExecuteCommandLists(1, commandLists);

    // From here, failure must not return to callers that may release the destination.
    ++m_fenceValue;

    result = m_commandQueue->Signal(m_fence, m_fenceValue);

    if (FAILED(result))
    {
        FailUploadSynchronization(m_device,
                                  "Failed to signal upload fence after submission. HRESULT: " + std::to_string(result));
    }

    unsigned long long completedValue = m_fence->GetCompletedValue();

    if (completedValue == UINT64_MAX)
    {
        FailUploadSynchronization(m_device, "Upload fence reports device removal after submission.");
    }

    if (completedValue < m_fenceValue)
    {
        result = m_fence->SetEventOnCompletion(m_fenceValue, static_cast<HANDLE>(m_fenceEvent));

        if (FAILED(result))
        {
            FailUploadSynchronization(m_device,
                                      "Failed to register upload fence event. HRESULT: " + std::to_string(result));
        }

        DWORD waitResult = WAIT_FAILED;

        {
            // S0.0 diagnostics: the calling thread blocks here until the copy completes.
            const StreamingTelemetry::Scope waitTiming(StreamingTelemetry::Metric::UploadWaitNs);
            waitResult = WaitLogged(static_cast<HANDLE>(m_fenceEvent), "The upload fence wait", [&]
            {
                return "fence " + std::to_string(m_fence->GetCompletedValue());
            });
        }

        if (waitResult == WAIT_FAILED)
        {
            const DWORD error = GetLastError();

            FailUploadSynchronization(m_device, "Upload fence wait failed. Win32 error: " + std::to_string(error));
        }

        if (waitResult != WAIT_OBJECT_0)
        {
            FailUploadSynchronization(m_device, "Unexpected upload fence wait result: " + std::to_string(waitResult));
        }
    }

    completedValue = m_fence->GetCompletedValue();

    if (completedValue == UINT64_MAX)
    {
        FailUploadSynchronization(m_device, "Upload fence reports device removal while verifying completion.");
    }

    if (completedValue < m_fenceValue)
    {
        FailUploadSynchronization(m_device,
                                  "Upload fence has not completed. Requested: " + std::to_string(m_fenceValue) +
                                      "; completed: " + std::to_string(completedValue));
    }

    uploadBuffer->Release();

    return true;
}

bool ResourceUploader::UploadBuffer(
    ID3D12Resource* destination,
    const void* data,
    size_t dataSize,
    D3D12_RESOURCE_STATES finalState,
    size_t destinationOffset)
{
    const UploadCallTelemetry telemetry;

    const bool canSubmit = m_commandQueue && m_commandAllocator && m_commandList && m_fence && m_fenceEvent;

    if (!m_device || !destination || !data || (!canSubmit && !m_deferredBatch))
    {
        return false;
    }

    if (dataSize == 0)
    {
        return false;
    }

    const D3D12_RESOURCE_DESC description = destination->GetDesc();

    if (description.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || destinationOffset > description.Width ||
        dataSize > description.Width - destinationOffset)
    {
        return false;
    }

    // A deferred batch's shared staging buffer, created by the first upload that fits in it.
    const bool shared = m_deferredBatch && dataSize <= m_deferredBatch->stagingCapacity - m_deferredBatch->stagingUsed;
    const size_t stagingOffset = shared ? m_deferredBatch->stagingUsed : 0;
    ID3D12Resource* uploadBuffer = shared ? m_deferredBatch->staging.Get() : nullptr;

    D3D12_HEAP_PROPERTIES heapProperties{};
    heapProperties.Type = D3D12_HEAP_TYPE_UPLOAD;

    D3D12_RESOURCE_DESC bufferDescription{};
    bufferDescription.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDescription.Width = shared ? m_deferredBatch->stagingCapacity : dataSize;

    bufferDescription.Height = 1;

    bufferDescription.DepthOrArraySize = 1;
    bufferDescription.MipLevels = 1;
    bufferDescription.SampleDesc.Count = 1;

    bufferDescription.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    HRESULT result = S_OK;

    if (!uploadBuffer)
    {
        // S0.0 diagnostics: the per-upload staging allocation and its size.
        const StreamingTelemetry::Scope stagingTiming(StreamingTelemetry::Metric::UploadStagingCreateNs);
        StreamingTelemetry::Add(StreamingTelemetry::Metric::UploadBytes, bufferDescription.Width);
        result = m_device->CreateCommittedResource(&heapProperties, D3D12_HEAP_FLAG_NONE, &bufferDescription,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&uploadBuffer));

        if (FAILED(result))
        {
            return false;
        }

        MemoryRegistry::TrackResource(uploadBuffer, MemoryCategory::UploadReadback);

        if (shared)
        {
            m_deferredBatch->staging.Attach(uploadBuffer);
        }
    }

    void* mappedData = nullptr;

    D3D12_RANGE readRange{};
    result = uploadBuffer->Map(0, &readRange, &mappedData);

    if (FAILED(result))
    {
        if (!shared)
        {
            uploadBuffer->Release();
        }

        return false;
    }

    std::memcpy(static_cast<std::byte*>(mappedData) + stagingOffset, data, dataSize);
    uploadBuffer->Unmap(0, nullptr);

    if (m_deferredBatch)
    {
        // S0.8B: no submission and no wait; the batch owns the staging buffer from here.
        DeferredBufferUpload deferred;
        deferred.destination = destination;
        deferred.destinationOffset = destinationOffset;
        deferred.stagingOffset = stagingOffset;

        if (shared)
        {
            deferred.staging = uploadBuffer;
            m_deferredBatch->stagingUsed = (std::min)(m_deferredBatch->stagingCapacity,
                stagingOffset + (dataSize + 15) / 16 * 16);
        }
        else
        {
            deferred.staging.Attach(uploadBuffer);
        }

        deferred.size = dataSize;
        deferred.finalState = finalState;
        m_deferredBatch->bytes += dataSize;
        m_deferredBatch->uploads.push_back(std::move(deferred));
        return true;
    }

    result = m_commandAllocator->Reset();

    if (FAILED(result))
    {
        uploadBuffer->Release();
        return false;
    }

    result = m_commandList->Reset(m_commandAllocator, nullptr);

    if (FAILED(result))
    {
        uploadBuffer->Release();
        return false;
    }

    // A COMMON buffer implicitly promotes to COPY_DEST for this first access.
    // The following barrier is in the same ExecuteCommandLists submission,
    // before buffer decay, so COPY_DEST is the correct StateBefore.

    // A placed buffer is activated before the copy that initializes it (TextureMemoryAllocator.h).
    TextureMemoryAllocator::RecordActivation(m_commandList, destination, D3D12_RESOURCE_STATE_COMMON);
    m_commandList->CopyBufferRegion(destination, destinationOffset, uploadBuffer, 0, dataSize);

    if (finalState != D3D12_RESOURCE_STATE_COPY_DEST)
    {
        D3D12_RESOURCE_BARRIER barrier{};

        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = destination;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = finalState;
        m_commandList->ResourceBarrier(1, &barrier);
    }

    return FinishUpload(uploadBuffer);
}
