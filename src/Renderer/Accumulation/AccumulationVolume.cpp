#include "Renderer/Accumulation/AccumulationVolume.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"
#include "Renderer/Decals/DecalCellHash.h"

#include <algorithm>
#include <cstring>

namespace
{
    constexpr D3D12_RESOURCE_STATES ShaderReadState =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    constexpr std::uint32_t SlotNone = 0xFFFFFFFFu;
    constexpr std::uint64_t EmptyKey = ~0ull;
    constexpr std::uint32_t WordsPerHashSlot = 4u;
    constexpr std::uint32_t WordsPerJob = 8u;
    // Dispatch groups per row (the apply pass reads the job index from x and y).
    constexpr std::uint32_t GroupsPerRow = 65535u;

    struct ApplyConstants
    {
        std::uint32_t poolIndex = 0;
        std::uint32_t jobCount = 0;
        std::uint32_t padding[2] = {};
    };
}

bool AccumulationVolume::Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& resourceHeap)
{
    Shutdown();
    m_device = device;
    m_resourceHeap = &resourceHeap;
    const Shader* applyShader = shaderLibrary.Load({"AccumulationApply.hlsl", "CSMain", ShaderStage::Compute});

    if(!device || !applyShader)
    {
        Log::Error("Accumulation volume: its apply shader is unavailable.");
        return false;
    }

    ComputePipelineDescription description;
    description.computeShader = applyShader;
    description.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::ShaderResource, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::ShaderResource, 1, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.rootParameters.push_back({RootParameterType::ShaderResource, 2, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.persistentCache = true;

    if(!m_apply.Initialize(device, description) || !EnsureTables())
    {
        Log::Error("Accumulation volume: cannot create its apply pipeline.");
        Shutdown();
        return false;
    }

    return true;
}

void AccumulationVolume::Shutdown()
{
    m_apply.Shutdown();
    m_pool.Shutdown();
    m_hash.Shutdown();
    m_tablesSubmission = UINT64_MAX;
    m_hashNeedsFullUpload = true;
    m_pages = Voxel::Residency::SlotAllocator(Accumulation::PoolPages);
    m_retiring.clear();
    m_hashKeys.clear();
    m_hashEntries.clear();
    m_dirtyHashSlots.clear();
    m_maximumProbe = 0;
    m_entries.clear();
    m_waiting.clear();
    m_waitingOrder.clear();
    m_resident = 0;
    m_jobWords.clear();
    m_jobOfKey.clear();
    m_splats.clear();
    m_jobSplats.clear();
    m_pageCount = 0;
}

bool AccumulationVolume::EnsureTables()
{
    if(m_pool.GetResource())
    {
        return true;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::CoreRenderer);
    const bool created = m_pool.InitializeGPUWritable(m_device, Accumulation::PoolBytes) &&
        m_pool.CreateRawSRV(m_device, *m_resourceHeap) && m_pool.CreateRawUAV(m_device, *m_resourceHeap) &&
        m_hash.InitializeGPUWritable(m_device, std::size_t{HashSlotCount} * WordsPerHashSlot * 4u) &&
        m_hash.CreateStructuredSRV(m_device, *m_resourceHeap, WordsPerHashSlot * 4u);

    if(!created)
    {
        Log::Error("Accumulation volume: cannot create its pool and brick hash.");
        m_pool.Shutdown();
        m_hash.Shutdown();
        return false;
    }

    m_pool.GetResource()->SetName(L"Accumulation brick pool");
    m_hash.GetResource()->SetName(L"Accumulation brick hash");
    m_tablesSubmission = UINT64_MAX;
    m_hashNeedsFullUpload = true;
    return true;
}

std::uint32_t AccumulationVolume::AllocatePage()
{
    const auto slots = m_pages.Allocate(1);

    if(!slots)
    {
        return SlotNone;
    }

    ++m_pageCount;
    return slots->front();
}

void AccumulationVolume::RetirePage(std::uint32_t slot)
{
    if(slot != SlotNone)
    {
        m_retiring.push_back(slot);
        --m_pageCount;
    }
}

void AccumulationVolume::HashWrite(std::uint32_t slot)
{
    std::uint32_t* words = &m_hashEntries[std::size_t{slot} * WordsPerHashSlot];
    const std::uint64_t key = m_hashKeys[slot];
    words[0] = static_cast<std::uint32_t>(key);
    words[1] = static_cast<std::uint32_t>(key >> 32u);
    words[2] = SlotNone;
    words[3] = SlotNone;

    if(key != EmptyKey)
    {
        const Entry& entry = m_entries.at(key);
        words[2] = entry.drySlot;
        words[3] = entry.snowSlot;
    }

    m_dirtyHashSlots.push_back(slot);
}

std::uint32_t AccumulationVolume::HashInsert(std::uint64_t key)
{
    const std::uint32_t mask = HashSlotCount - 1u;
    std::uint32_t slot = DecalCellHash::HashOf(key) & mask;

    for(std::uint32_t step = 0; step < HashSlotCount; ++step)
    {
        if(m_hashKeys[slot] == key || m_hashKeys[slot] == EmptyKey)
        {
            m_hashKeys[slot] = key;
            m_maximumProbe = (std::max)(m_maximumProbe, step + 1u);
            return slot;
        }

        slot = (slot + 1u) & mask;
    }

    return SlotNone;
}

void AccumulationVolume::HashErase(std::uint64_t key)
{
    const auto found = m_entries.find(key);

    if(found == m_entries.end())
    {
        return;
    }

    // Backward-shift deletion keeps every remaining key reachable from its home slot without tombstones.
    const std::uint32_t mask = HashSlotCount - 1u;
    std::uint32_t hole = found->second.hashSlot;
    m_hashKeys[hole] = EmptyKey;
    std::uint32_t probe = (hole + 1u) & mask;

    while(m_hashKeys[probe] != EmptyKey)
    {
        const std::uint64_t moving = m_hashKeys[probe];
        const std::uint32_t home = DecalCellHash::HashOf(moving) & mask;
        const bool homeBetween = hole <= probe ? (home > hole && home <= probe) : (home > hole || home <= probe);

        if(!homeBetween)
        {
            m_hashKeys[hole] = moving;
            m_hashKeys[probe] = EmptyKey;
            m_entries.at(moving).hashSlot = hole;
            HashWrite(hole);
            hole = probe;
        }

        probe = (probe + 1u) & mask;
    }

    m_entries.erase(found);
    HashWrite(hole);
}

void AccumulationVolume::RemoveBrick(std::uint64_t key)
{
    // The order list keeps the key; Record skips keys no longer waiting.
    m_waiting.erase(key);

    const auto found = m_entries.find(key);

    if(found == m_entries.end())
    {
        return;
    }

    RetirePage(found->second.drySlot);
    RetirePage(found->second.snowSlot);
    HashErase(key);
}

void AccumulationVolume::RemoveSnowPage(std::uint64_t key)
{
    const auto waiting = m_waiting.find(key);

    if(waiting != m_waiting.end())
    {
        waiting->second.snow.reset();
    }

    const auto found = m_entries.find(key);

    if(found == m_entries.end() || found->second.snowSlot == SlotNone)
    {
        return;
    }

    RetirePage(found->second.snowSlot);
    found->second.snowSlot = SlotNone;
    HashWrite(found->second.hashSlot);
}

void AccumulationVolume::QueueCopy(std::uint64_t key, const Accumulation::Store& store)
{
    const Accumulation::Brick* brick = store.Find(key);

    if(!brick)
    {
        RemoveBrick(key);
        return;
    }

    // A job already made for the brick this frame would apply on top of the copy, which already holds its splats.
    const auto job = m_jobOfKey.find(key);

    if(job != m_jobOfKey.end())
    {
        m_jobWords[std::size_t{job->second} * WordsPerJob + 3u] = 0u;
        m_jobOfKey.erase(job);
    }

    const auto [waiting, inserted] = m_waiting.try_emplace(key);

    if(inserted)
    {
        m_waitingOrder.push_back(key);
    }

    waiting->second.dry = brick->dry;
    waiting->second.snow = brick->snow ? std::make_unique<Accumulation::Page>(*brick->snow) : nullptr;
}

void AccumulationVolume::Apply(const Accumulation::FrameInput& frame, const Accumulation::Store& store)
{
    if(m_hashKeys.empty())
    {
        m_hashKeys.assign(HashSlotCount, EmptyKey);
        m_hashEntries.assign(std::size_t{HashSlotCount} * WordsPerHashSlot, SlotNone);
        m_hashNeedsFullUpload = true;
    }

    // Stage 1: a new scene starts from no bricks.
    if(frame.reset)
    {
        for(const auto& [key, entry] : m_entries)
        {
            RetirePage(entry.drySlot);
            RetirePage(entry.snowSlot);
        }

        m_entries.clear();
        m_waiting.clear();
        m_waitingOrder.clear();
        m_hashKeys.assign(HashSlotCount, EmptyKey);
        m_hashEntries.assign(std::size_t{HashSlotCount} * WordsPerHashSlot, SlotNone);
        m_dirtyHashSlots.clear();
        m_maximumProbe = 0;
        m_hashNeedsFullUpload = true;
        m_jobWords.clear();
        m_jobOfKey.clear();
        m_splats.clear();
        m_jobSplats.clear();
    }

    // Stage 2: removals, then whole-brick copies.
    for(const std::uint64_t key : frame.removed)
    {
        RemoveBrick(key);
    }

    for(const std::uint64_t key : frame.snowRemoved)
    {
        RemoveSnowPage(key);
    }

    for(const std::uint64_t key : frame.uploads)
    {
        QueueCopy(key, store);
    }

    // Stage 3: jobs on resident bricks; a brick waiting for its copy takes the store's pages again instead.
    const std::uint32_t splatBase = static_cast<std::uint32_t>(m_splats.size());
    m_splats.insert(m_splats.end(), frame.splats.begin(), frame.splats.end());

    for(const Accumulation::FrameInput::Job& job : frame.jobs)
    {
        const auto entry = m_entries.find(job.key);
        const std::uint32_t jobCount = static_cast<std::uint32_t>(m_jobWords.size() / WordsPerJob);
        const bool fits = jobCount < JobsPerFrame && m_jobSplats.size() + job.splatCount <= JobSplatsPerFrame;

        if(m_waiting.contains(job.key) || entry == m_entries.end() || !fits ||
            (job.hasSnow && entry->second.snowSlot == SlotNone))
        {
            QueueCopy(job.key, store);
            continue;
        }

        std::int32_t brickX = 0;
        std::int32_t brickY = 0;
        std::int32_t brickZ = 0;
        Accumulation::BrickCoordinate(job.key, brickX, brickY, brickZ);
        const std::uint32_t words[WordsPerJob] = {entry->second.drySlot, job.hasSnow ? entry->second.snowSlot : SlotNone,
            static_cast<std::uint32_t>(m_jobSplats.size()), job.splatCount,
            static_cast<std::uint32_t>(brickX * Accumulation::BrickVoxels),
            static_cast<std::uint32_t>(brickY * Accumulation::BrickVoxels),
            static_cast<std::uint32_t>(brickZ * Accumulation::BrickVoxels), 0u};
        m_jobOfKey[job.key] = jobCount;
        m_jobWords.insert(m_jobWords.end(), std::begin(words), std::end(words));

        for(std::uint32_t index = 0; index < job.splatCount; ++index)
        {
            m_jobSplats.push_back(splatBase + frame.jobSplats[job.firstSplat + index]);
        }
    }
}

bool AccumulationVolume::Record(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer,
    std::uint64_t lastSubmissionFence, std::uint64_t completedFence)
{
    // Pages last read by submitted frames come back once the GPU finished them.
    m_pages.Retire(m_retiring, lastSubmissionFence);
    m_retiring.clear();
    m_pages.Collect(completedFence);
    m_lastJobs = 0;
    m_lastCopies = 0;

    if(!commandList || !IsInitialized() || !EnsureTables())
    {
        return false;
    }

    if(m_tablesSubmission != lastSubmissionFence)
    {
        m_pool.AssumeDecayedToCommon();
        m_hash.AssumeDecayedToCommon();
        m_tablesSubmission = lastSubmissionFence;
    }

    // Stage 1: whole-brick copies, oldest first, within the frame's budget.
    bool poolCopied = false;
    bool complete = true;

    while(!m_waitingOrder.empty() && m_lastCopies < PageCopiesPerFrame)
    {
        const std::uint64_t key = m_waitingOrder.front();
        const auto waiting = m_waiting.find(key);

        if(waiting == m_waiting.end())
        {
            m_waitingOrder.pop_front();
            continue;
        }

        // Its pages: a resident brick keeps its slots (the copy lands after every earlier reader on this queue).
        const bool resident = m_entries.contains(key);
        Entry entry = resident ? m_entries.at(key) : Entry{};
        const bool wantsSnow = waiting->second.snow != nullptr;
        const std::uint32_t pagesNeeded = (entry.drySlot == SlotNone ? 1u : 0u) +
            (wantsSnow && entry.snowSlot == SlotNone ? 1u : 0u);

        // The pool is full (pages still retiring): wait for them.
        if(m_pages.FreeCount() < pagesNeeded)
        {
            break;
        }

        const std::uint32_t newDry = entry.drySlot == SlotNone ? AllocatePage() : entry.drySlot;
        const std::uint32_t newSnow = wantsSnow ? (entry.snowSlot == SlotNone ? AllocatePage() : entry.snowSlot) : SlotNone;

        UploadLocation drySource;
        UploadLocation snowSource;
        const bool uploaded = uploadBuffer.Allocate(waiting->second.dry.data(), Accumulation::PageBytes, 16, drySource) != 0 &&
            (!wantsSnow || uploadBuffer.Allocate(waiting->second.snow->data(), Accumulation::PageBytes, 16, snowSource) != 0);

        if(!uploaded)
        {
            complete = false;
            break;
        }

        if(!poolCopied)
        {
            m_pool.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
            poolCopied = true;
        }

        commandList->CopyBufferRegion(m_pool.GetResource(), std::uint64_t{newDry} * Accumulation::PageBytes, drySource.resource,
            drySource.offset, Accumulation::PageBytes);

        if(wantsSnow)
        {
            commandList->CopyBufferRegion(m_pool.GetResource(), std::uint64_t{newSnow} * Accumulation::PageBytes,
                snowSource.resource, snowSource.offset, Accumulation::PageBytes);
        }

        // A resident brick that lost its snow page gives it back.
        if(!wantsSnow && entry.snowSlot != SlotNone)
        {
            RetirePage(entry.snowSlot);
        }

        entry.drySlot = newDry;
        entry.snowSlot = newSnow;

        if(!resident)
        {
            entry.hashSlot = HashInsert(key);
        }

        m_entries[key] = entry;
        HashWrite(entry.hashSlot);
        m_lastCopies += wantsSnow ? 2u : 1u;
        m_waiting.erase(waiting);
        m_waitingOrder.pop_front();
    }

    // Stage 2: the hash slots that changed (the whole hash once, at creation or after a reset).
    if(m_hashNeedsFullUpload && !m_hashEntries.empty())
    {
        m_dirtyHashSlots.clear();
        UploadLocation source;

        if(uploadBuffer.Allocate(m_hashEntries.data(), m_hashEntries.size() * 4u, 16, source) == 0)
        {
            return false;
        }

        m_hash.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        commandList->CopyBufferRegion(m_hash.GetResource(), 0, source.resource, source.offset, m_hashEntries.size() * 4u);
        m_hashNeedsFullUpload = false;
    }
    else if(!m_dirtyHashSlots.empty())
    {
        std::sort(m_dirtyHashSlots.begin(), m_dirtyHashSlots.end());
        m_dirtyHashSlots.erase(std::unique(m_dirtyHashSlots.begin(), m_dirtyHashSlots.end()), m_dirtyHashSlots.end());
        m_hash.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        const std::size_t slotBytes = WordsPerHashSlot * 4u;

        for(std::size_t index = 0; index < m_dirtyHashSlots.size();)
        {
            std::size_t end = index + 1;

            while(end < m_dirtyHashSlots.size() && m_dirtyHashSlots[end] == m_dirtyHashSlots[end - 1] + 1)
            {
                ++end;
            }

            const std::size_t first = m_dirtyHashSlots[index];
            const std::size_t count = m_dirtyHashSlots[end - 1] + 1 - first;
            UploadLocation source;

            if(uploadBuffer.Allocate(&m_hashEntries[first * WordsPerHashSlot], count * slotBytes, 16, source) == 0)
            {
                // Everything goes again next frame.
                m_hashNeedsFullUpload = true;
                return false;
            }

            commandList->CopyBufferRegion(m_hash.GetResource(), first * slotBytes, source.resource, source.offset,
                count * slotBytes);
            index = end;
        }

        m_dirtyHashSlots.clear();
    }

    // Stage 3: the apply jobs.
    const std::uint32_t jobCount = static_cast<std::uint32_t>(m_jobWords.size() / WordsPerJob);

    if(jobCount != 0)
    {
        ApplyConstants constants;
        constants.poolIndex = m_pool.GetUAVDescriptorIndex();
        constants.jobCount = jobCount;
        const D3D12_GPU_VIRTUAL_ADDRESS constantAddress = uploadBuffer.Allocate(&constants, sizeof(constants),
            D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
        const D3D12_GPU_VIRTUAL_ADDRESS jobAddress = uploadBuffer.Allocate(m_jobWords.data(), m_jobWords.size() * 4u, 16);
        const D3D12_GPU_VIRTUAL_ADDRESS splatAddress = uploadBuffer.Allocate(m_splats.data(),
            m_splats.size() * sizeof(Accumulation::QuantizedSplat), 16);
        const D3D12_GPU_VIRTUAL_ADDRESS jobSplatAddress = uploadBuffer.Allocate(m_jobSplats.data(), m_jobSplats.size() * 4u, 16);

        if(constantAddress == 0 || jobAddress == 0 || splatAddress == 0 || jobSplatAddress == 0)
        {
            Log::Error("Accumulation volume: the frame's upload space ran out; its splats are dropped.");
            complete = false;
        }
        else
        {
            m_pool.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // The upload stage records before the frame binds its heaps; the shader indexes the heap directly.
            ID3D12DescriptorHeap* heaps[]{m_resourceHeap->GetHeap()};
            commandList->SetDescriptorHeaps(1, heaps);
            m_apply.Bind(commandList);
            commandList->SetComputeRootConstantBufferView(0, constantAddress);
            commandList->SetComputeRootShaderResourceView(1, jobAddress);
            commandList->SetComputeRootShaderResourceView(2, splatAddress);
            commandList->SetComputeRootShaderResourceView(3, jobSplatAddress);
            const std::uint32_t rows = (jobCount + GroupsPerRow - 1u) / GroupsPerRow;
            commandList->Dispatch((std::min)(jobCount, GroupsPerRow), rows, 1);
            m_lastJobs = jobCount;
        }
    }

    m_jobWords.clear();
    m_jobOfKey.clear();
    m_splats.clear();
    m_jobSplats.clear();

    // Stage 4: readable by every stage.
    m_pool.Transition(commandList, ShaderReadState);
    m_hash.Transition(commandList, ShaderReadState);
    m_resident = static_cast<std::uint32_t>(m_entries.size());
    return complete;
}

AccumulationVolume::Statistics AccumulationVolume::GetStatistics() const
{
    Statistics statistics;
    statistics.bricks = static_cast<std::uint32_t>(m_entries.size());
    statistics.pages = m_pageCount;

    statistics.waitingCopies = static_cast<std::uint32_t>(m_waiting.size());
    statistics.maximumProbe = m_maximumProbe;
    statistics.jobs = m_lastJobs;
    statistics.pagesCopied = m_lastCopies;
    return statistics;
}
