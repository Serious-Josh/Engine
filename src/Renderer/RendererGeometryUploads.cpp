#include "Renderer.h"
#include "MeshArena.h"
#include "TextureMemoryAllocator.h"
#include "MemoryBudget.h"
#include "Debug/StreamingTelemetry.h"

#include <algorithm>
#include <unordered_set>
#include <vector>

// S0.8B asynchronous geometry uploads: staged buffer copies recorded into frame recordings on the frame queue (which
// orders them before every later BLAS build and draw), confirmed by that frame's submission, with staging retired behind
// its fence. Ownership and lifetime are described in Renderer.h.
namespace
{
constexpr size_t MaximumQueuedGeometryBytes = 128ull << 20;
constexpr size_t GeometryBytesPerFrame = 32ull << 20;
// Phase C: a geometry batch under this many bytes is recorded on the frame list even with copy-queue uploads on.
constexpr size_t CopyQueueMinimumBatchBytes = 256ull << 10;
}

bool Renderer::CanQueueGeometryUploads(size_t bytes) const noexcept
{
    size_t queued = 0;

    for(const auto& batch : m_geometryUploads)
    {
        queued += batch.batch.bytes;
    }

    for(const auto& retirement : m_geometryStagingRetirements)
    {
        queued += retirement.bytes;
    }

    for(const auto& retirement : m_geometryCopyStagingRetirements)
    {
        queued += retirement.bytes;
    }

    return m_scene->sceneResourceLifetime != 0 && bytes <= MaximumQueuedGeometryBytes && queued + bytes <= MaximumQueuedGeometryBytes;
}

bool Renderer::IsGeometryUploadQueueFull(size_t bytes) const noexcept
{
    return m_scene->sceneResourceLifetime != 0 && bytes <= MaximumQueuedGeometryBytes && !CanQueueGeometryUploads(bytes);
}

std::uint64_t Renderer::QueueGeometryUploads(DeferredBufferUploadBatch&& batch)
{
    if(batch.uploads.empty() || !CanQueueGeometryUploads(batch.bytes))
    {
        return 0;
    }

    const std::uint64_t ticket = ++m_geometryUploadTicket;
    m_geometryUploads.push_back({ticket, std::move(batch), m_scene->sceneResourceLifetime});
    m_geometryUploadStates[ticket] = GeometryUploadState::Queued;
    StreamingTelemetry::Add(StreamingTelemetry::Metric::GeometryUploadsQueued, 1);
    return ticket;
}

Renderer::GeometryUploadState Renderer::TakeGeometryUploadState(std::uint64_t ticket)
{
    const auto found = m_geometryUploadStates.find(ticket);

    if(found == m_geometryUploadStates.end())
    {
        return GeometryUploadState::Unknown;
    }

    const auto state = found->second;

    if(state == GeometryUploadState::Submitted)
    {
        m_geometryUploadStates.erase(found);
    }

    return state;
}

void Renderer::CancelGeometryUpload(std::uint64_t ticket) noexcept
{
    // Only copies not yet recorded are dropped; recorded and submitted copies retire behind their fence as usual.
    std::erase_if(m_geometryUploads, [&](const auto& batch) { return batch.ticket == ticket && !batch.recordedUncommitted; });
    m_geometryUploadStates.erase(ticket);
}

void Renderer::RecordGeometryUploads(ID3D12GraphicsCommandList* commandList)
{
    if(!commandList)
    {
        return;
    }

    // Memory expansion phase C: batches whose copies completed on the copy queue: their destinations decayed to COMMON there;
    // this frame list takes them to their final states, and its submission publishes them.
    if(!m_copiedGeometryUploads.empty())
    {
        const std::uint64_t copyCompleted = m_commandContext.GetCopyCompletedFenceValue();
        std::vector<D3D12_RESOURCE_BARRIER> finish;

        for(auto& batch : m_copiedGeometryUploads)
        {
            if(batch.finishRecorded || batch.copyFence > copyCompleted)
            {
                continue;
            }

            for(const auto& [destination, state] : batch.destinations)
            {
                if(state != D3D12_RESOURCE_STATE_COMMON)
                {
                    D3D12_RESOURCE_BARRIER barrier{};
                    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    barrier.Transition.pResource = destination;
                    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                    barrier.Transition.StateAfter = state;
                    finish.push_back(barrier);
                }
            }

            batch.finishRecorded = true;
        }

        if(!finish.empty())
        {
            commandList->ResourceBarrier(static_cast<UINT>(finish.size()), finish.data());
        }
    }

    if(m_geometryUploads.empty())
    {
        return;
    }

    const StreamingTelemetry::Scope recordTiming(StreamingTelemetry::Metric::GeometryUploadRecordNs);
    size_t recorded = 0;
    std::vector<const DeferredBufferUpload*> uploads;
    std::vector<const DeferredBufferUpload*> copies;
    // Copy queue: the frame's shared byte budget (textures recorded first), at least one batch when nothing else was.
    const bool copyQueue = CopyUploadsEnabled();
    ID3D12GraphicsCommandList* copyCommands = nullptr;
    const std::uint64_t budget = copyQueue ? m_uploadBytesPerFrame : GeometryBytesPerFrame;

    for(auto& batch : m_geometryUploads)
    {
        // Stage 2: a frame copies the queued geometry of every live scene slot (destinations are the catalogs' meshes).
        if(batch.recordedUncommitted || batch.uncertain || !IsLiveSceneLifetime(batch.lifetime))
        {
            continue;
        }

        const std::uint64_t frameBytes = copyQueue ? m_uploadBytesThisFrame + recorded : recorded;

        if(frameBytes > 0 && frameBytes + batch.batch.bytes > budget)
        {
            break;
        }

        // A shared mesh block (MeshArena) may have been read by this frame already: its copies stay on the frame list. A small
        // batch does too: the copy queue would publish it a frame later (it finishes on the next frame list) for no GPU time
        // saved (a scene's first meshes are small batches; NeonCity's first lit frame moved past a stall frame).
        const bool arena = std::any_of(batch.batch.uploads.begin(), batch.batch.uploads.end(),
            [](const DeferredBufferUpload& upload) { return upload.finalState == MeshArena::ReadState; });
        const bool bulk = batch.batch.bytes >= CopyQueueMinimumBatchBytes;

        if(copyQueue && !arena && bulk && !copyCommands)
        {
            copyCommands = m_commandContext.BeginCopyUploads();
        }

        batch.copyQueue = copyQueue && !arena && bulk && copyCommands != nullptr;

        for(const auto& upload : batch.batch.uploads)
        {
            (batch.copyQueue ? copies : uploads).push_back(&upload);
        }

        batch.recordedUncommitted = true;
        recorded += batch.batch.bytes;
    }

    m_uploadBytesThisFrame += recorded;

    if(!copies.empty())
    {
        // Activations on the frame list (the copy queue waits for this frame); the copies on the copy list, where the fresh
        // COMMON buffers are promoted to COPY_DEST.
        std::unordered_set<ID3D12Resource*> activated;

        for(const DeferredBufferUpload* upload : copies)
        {
            if(activated.insert(upload->destination).second)
            {
                TextureMemoryAllocator::RecordActivation(commandList, upload->destination, D3D12_RESOURCE_STATE_COMMON);
            }
        }

        for(const DeferredBufferUpload* upload : copies)
        {
            copyCommands->CopyBufferRegion(upload->destination, upload->destinationOffset, upload->staging.Get(),
                upload->stagingOffset, upload->size);
            StreamingTelemetry::Add(StreamingTelemetry::Metric::CopyQueueUploadBytes, upload->size);
        }
    }

    std::vector<D3D12_RESOURCE_BARRIER> toCopy;
    std::vector<D3D12_RESOURCE_BARRIER> toRead;
    std::unordered_set<ID3D12Resource*> destinations;

    const auto transition = [](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        return barrier;
    };

    for(const DeferredBufferUpload* upload : uploads)
    {
        if(!destinations.insert(upload->destination).second)
        {
            continue;
        }

        TextureMemoryAllocator::RecordActivation(commandList, upload->destination, D3D12_RESOURCE_STATE_COMMON);

        // A shared mesh block: this frame may already have read its other meshes. Any other destination is a fresh COMMON
        // buffer no recording has used, which the copy promotes to COPY_DEST.
        if(upload->finalState == MeshArena::ReadState)
        {
            toCopy.push_back(transition(upload->destination, MeshArena::ReadState, D3D12_RESOURCE_STATE_COPY_DEST));
        }

        // The same final state the synchronous uploader establishes within its submission.
        if(upload->finalState != D3D12_RESOURCE_STATE_COPY_DEST)
        {
            toRead.push_back(transition(upload->destination, D3D12_RESOURCE_STATE_COPY_DEST, upload->finalState));
        }
    }

    if(!toCopy.empty())
    {
        commandList->ResourceBarrier(static_cast<UINT>(toCopy.size()), toCopy.data());
    }

    for(const DeferredBufferUpload* upload : uploads)
    {
        commandList->CopyBufferRegion(upload->destination, upload->destinationOffset, upload->staging.Get(),
            upload->stagingOffset, upload->size);
    }

    if(!toRead.empty())
    {
        commandList->ResourceBarrier(static_cast<UINT>(toRead.size()), toRead.data());
    }

    StreamingTelemetry::Add(StreamingTelemetry::Metric::GeometryUploadBytes, recorded);
}

void Renderer::CommitGeometryUploadSubmission(bool executed)
{
    const std::uint64_t fence = m_commandContext.GetLastSubmissionFenceValue();
    const std::uint64_t copyFence = executed ? m_commandContext.GetLastCopySubmissionFenceValue() : 0;

    if(executed)
    {
        m_lastFrameUploadBytes = m_uploadBytesThisFrame;
        m_totalUploadBytes += m_uploadBytesThisFrame;
    }

    // Phase C: the Memory Profiler's upload lines (the statistics as this frame leaves them).
    {
        const UploadQueueStatistics statistics = GetUploadQueueStatistics();
        MemoryBudget::SetUploadActivity({statistics.copyQueue, statistics.budgetBytesPerFrame, statistics.lastFrameBytes,
            statistics.backlogBytes, statistics.backlogUploads, statistics.awaitingFinish, statistics.ringUsedBytes,
            statistics.ringCapacityBytes, statistics.copySubmissions, statistics.totalBytes});
    }

    // Phase C: copy-queue batches whose final transitions this frame recorded are published by its submission.
    for(auto batch = m_copiedGeometryUploads.begin(); batch != m_copiedGeometryUploads.end();)
    {
        if(!batch->finishRecorded)
        {
            ++batch;
            continue;
        }

        // A cancelled ticket stays forgotten.
        if(const auto state = m_geometryUploadStates.find(batch->ticket); state != m_geometryUploadStates.end())
        {
            state->second = executed ? GeometryUploadState::Submitted : GeometryUploadState::Uncertain;
        }

        batch = m_copiedGeometryUploads.erase(batch);
    }

    for(auto batch = m_geometryUploads.begin(); batch != m_geometryUploads.end();)
    {
        if(!batch->recordedUncommitted)
        {
            ++batch;
            continue;
        }

        if(!executed || (batch->copyQueue && copyFence == 0))
        {
            // The copies may or may not execute: never publish, and keep the staging until the next GPU drain.
            batch->uncertain = true;
            batch->recordedUncommitted = false;
            m_geometryUploadStates[batch->ticket] = GeometryUploadState::Uncertain;
            ++batch;
            continue;
        }

        if(batch->copyQueue)
        {
            // The copies run on the copy queue: staging retires behind its fence, and the ticket stays Queued until a frame
            // list has finished the destinations.
            CopiedGeometryUpload copied{batch->ticket, copyFence, batch->batch.bytes};

            for(auto& upload : batch->batch.uploads)
            {
                if(std::find_if(copied.destinations.begin(), copied.destinations.end(),
                    [&](const auto& entry) { return entry.first == upload.destination; }) == copied.destinations.end())
                {
                    copied.destinations.emplace_back(upload.destination, upload.finalState);
                }

                m_geometryCopyStagingRetirements.push_back({copyFence, upload.size, std::move(upload.staging)});
            }

            m_copiedGeometryUploads.push_back(std::move(copied));
            batch = m_geometryUploads.erase(batch);
            continue;
        }

        for(auto& upload : batch->batch.uploads)
        {
            m_geometryStagingRetirements.push_back({fence, upload.size, std::move(upload.staging)});
        }

        m_geometryUploadStates[batch->ticket] = GeometryUploadState::Submitted;
        batch = m_geometryUploads.erase(batch);
    }
}

void Renderer::CollectGeometryUploadRetirements()
{
    const std::uint64_t completed = m_commandContext.GetCompletedFenceValue();
    std::erase_if(m_geometryStagingRetirements, [&](const auto& retirement) { return retirement.fence <= completed; });
    const std::uint64_t copyCompleted = m_commandContext.GetCopyCompletedFenceValue();
    std::erase_if(m_geometryCopyStagingRetirements,
        [&](const auto& retirement) { return retirement.fence <= copyCompleted; });

    // A finish recorded in a frame that never reached submission is recorded again by the next frame.
    for(auto& batch : m_copiedGeometryUploads)
    {
        if(batch.finishRecorded && !m_activeRecordingGeneration)
        {
            batch.finishRecorded = false;
        }
    }

    // A frame that recorded copies but never reached submission (an early failure return) leaves them unsubmitted: the
    // command list is reset before reuse, so they are simply recorded again.
    for(auto& batch : m_geometryUploads)
    {
        if(batch.recordedUncommitted && !m_activeRecordingGeneration)
        {
            batch.recordedUncommitted = false;
        }
    }
}

void Renderer::ReleaseGeometryUploads() noexcept
{
    // After a confirmed GPU drain: no copy can still read staging or write a destination.
    for(const auto& batch : m_geometryUploads)
    {
        m_geometryUploadStates.erase(batch.ticket);
    }

    m_geometryUploads.clear();
    m_geometryStagingRetirements.clear();

    // The drain covered the copy queue (CommandContext::WaitForGPU).
    for(const auto& batch : m_copiedGeometryUploads)
    {
        m_geometryUploadStates.erase(batch.ticket);
    }

    m_copiedGeometryUploads.clear();
    m_geometryCopyStagingRetirements.clear();
}
