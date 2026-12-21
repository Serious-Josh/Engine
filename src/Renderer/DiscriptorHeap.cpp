#include "DescriptorHeap.h"
#include "Core/Log.h"

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <string>
#include <utility>

DescriptorHeap::DescriptorHeap(DescriptorHeap&& other) noexcept
    : m_heap(other.m_heap), m_type(other.m_type), m_descriptorSize(other.m_descriptorSize),
      m_capacity(other.m_capacity), m_shaderVisible(other.m_shaderVisible),
      m_freeIndices(std::move(other.m_freeIndices)), m_peakAllocated(other.m_peakAllocated),
      m_failedAllocations(other.m_failedAllocations), m_exhaustionReported(other.m_exhaustionReported),
      m_deferredFrees(other.m_deferredFrees), m_mutex(std::move(other.m_mutex)),
      m_pendingFrees(std::move(other.m_pendingFrees))
{
    other.m_mutex = std::make_unique<std::mutex>();
    other.m_heap = nullptr;
    other.m_descriptorSize = 0;
    other.m_capacity = 0;
}

DescriptorHeap& DescriptorHeap::operator=(DescriptorHeap&& other) noexcept
{
    if (this != &other)
    {
        Shutdown();

        m_heap = other.m_heap;
        m_type = other.m_type;
        m_descriptorSize = other.m_descriptorSize;
        m_capacity = other.m_capacity;

        m_shaderVisible = other.m_shaderVisible;
        m_freeIndices = std::move(other.m_freeIndices);
        m_peakAllocated = other.m_peakAllocated;
        m_failedAllocations = other.m_failedAllocations;
        m_exhaustionReported = other.m_exhaustionReported;
        m_deferredFrees = other.m_deferredFrees;
        m_pendingFrees = std::move(other.m_pendingFrees);
        other.m_pendingFrees.clear();

        other.m_heap = nullptr;
        other.m_descriptorSize = 0;
        other.m_capacity = 0;
    }

    return *this;
}

bool DescriptorHeap::Initialize(

    ID3D12Device* device,
    D3D12_DESCRIPTOR_HEAP_TYPE type,
    unsigned int capacity,
    bool shaderVisible)
{
    m_type = type;
    m_capacity = capacity;
    m_shaderVisible = shaderVisible;

    D3D12_DESCRIPTOR_HEAP_DESC description{};
    description.Type = type;
    description.NumDescriptors = capacity;
    description.Flags = shaderVisible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

    HRESULT result = device->CreateDescriptorHeap(&description, IID_PPV_ARGS(&m_heap));

    if (FAILED(result))
    {
        m_heap = nullptr;
        return false;
    }

    m_descriptorSize = device->GetDescriptorHandleIncrementSize(type);

    m_freeIndices.clear();
    m_freeIndices.reserve(m_capacity);
    m_peakAllocated = 0;
    m_failedAllocations = 0;
    m_exhaustionReported = false;

    for (unsigned int i = m_capacity; i > 0; --i)
    {
        m_freeIndices.push_back(i - 1);
    }

    return true;
}

void DescriptorHeap::Shutdown()
{
    if (m_heap)
    {
        m_heap->Release();
        m_heap = nullptr;
    }

    const std::lock_guard lock(*m_mutex);
    m_freeIndices.clear();
    m_descriptorSize = 0;
    m_capacity = 0;
    m_pendingFrees.clear();
}

unsigned int DescriptorHeap::Allocate()
{
    const std::lock_guard lock(*m_mutex);

    if (m_freeIndices.empty())
    {
        ++m_failedAllocations;

        // Callers own retry policy. Report the episode once rather than on every
        // retried allocation, so a persistent shortage cannot flood the log.
        if (!m_exhaustionReported)
        {
            m_exhaustionReported = true;
            Log::Error("Descriptor heap is full (capacity " + std::to_string(m_capacity) +
                "). Further failures are counted but not logged until a descriptor is released.");
        }

        return UINT_MAX;
    }

    unsigned int index = m_freeIndices.back();
    m_freeIndices.pop_back();

    const size_t allocated = m_capacity - m_freeIndices.size();

    if (allocated > m_peakAllocated)
    {
        m_peakAllocated = allocated;
    }

    return index;
}

size_t DescriptorHeap::GetAvailableCount() const noexcept
{
    const std::lock_guard lock(*m_mutex);
    return m_freeIndices.size();
}

bool DescriptorHeap::Reserve(unsigned int index)
{
    const std::lock_guard lock(*m_mutex);
    const auto found = std::find(m_freeIndices.begin(), m_freeIndices.end(), index);

    if(found == m_freeIndices.end())
    {
        return false;
    }

    m_freeIndices.erase(found);
    m_peakAllocated = (std::max)(m_peakAllocated, static_cast<size_t>(m_capacity - m_freeIndices.size()));
    return true;
}

void DescriptorHeap::Free(unsigned int index)
{
    if (index >= m_capacity)
    {
        return;
    }

    const std::lock_guard lock(*m_mutex);

    if (m_deferredFrees)
    {
        m_pendingFrees.push_back({index});
        return;
    }

    m_freeIndices.push_back(index);
    m_exhaustionReported = false;
}

void DescriptorHeap::EnableDeferredFrees()
{
#ifdef NDEBUG
    m_deferredFrees = true;
#else
    const char* value = std::getenv("ENGINE_DESCRIPTOR_DEFERRED_FREE");
    m_deferredFrees = !(value && value[0] == '0');
#endif
}

void DescriptorHeap::Collect(std::uint64_t submissionLifetime, std::uint64_t lastSubmittedFence, std::uint64_t completedFence)
{
    const std::lock_guard lock(*m_mutex);

    if (m_pendingFrees.empty())
    {
        return;
    }

    const bool completedFenceKnown = completedFence != UINT64_MAX;
    const size_t freeBefore = m_freeIndices.size();

    std::erase_if(m_pendingFrees, [&](PendingFree& pending)
    {
        if (!pending.stamped)
        {
            pending.stamped = true;
            pending.submissionLifetime = submissionLifetime;
            pending.reusableAfterFence = lastSubmittedFence;
        }

        const bool earlierLifetime = pending.submissionLifetime != submissionLifetime;
        const bool fenceCompleted = completedFenceKnown && completedFence >= pending.reusableAfterFence;

        if (!earlierLifetime && !fenceCompleted)
        {
            return false;
        }

        m_freeIndices.push_back(pending.index);
        return true;
    });

    if (m_freeIndices.size() != freeBefore)
    {
        m_exhaustionReported = false;
    }
}

size_t DescriptorHeap::GetPendingCount() const
{
    const std::lock_guard lock(*m_mutex);
    return m_pendingFrees.size();
}

void DescriptorHeap::CollectReleased(std::vector<std::uint8_t>& released) const
{
    const std::lock_guard lock(*m_mutex);
    released.assign(m_capacity, 0);

    for (const unsigned int index : m_freeIndices)
    {
        released[index] = 1;
    }

    for (const PendingFree& pending : m_pendingFrees)
    {
        // Not stamped yet: released during this frame, whose own fence it will wait for.
        if (pending.stamped)
        {
            released[pending.index] = 1;
        }
    }
}

DescriptorHeap::Statistics DescriptorHeap::GetStatistics() const noexcept
{
    const std::lock_guard lock(*m_mutex);
    Statistics statistics;
    statistics.capacity = m_capacity;
    statistics.available = m_freeIndices.size();
    statistics.pending = m_pendingFrees.size();
    // Indices waiting for the frame queue are released, not in use.
    statistics.allocated = m_capacity - m_freeIndices.size() - statistics.pending;
    statistics.peakAllocated = m_peakAllocated;
    statistics.failedAllocations = m_failedAllocations;
    return statistics;
}

D3D12_CPU_DESCRIPTOR_HANDLE DescriptorHeap::GetCPUHandle(unsigned int index) const
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle = m_heap->GetCPUDescriptorHandleForHeapStart();

    handle.ptr += static_cast<SIZE_T>(index) * m_descriptorSize;

    return handle;
}

D3D12_GPU_DESCRIPTOR_HANDLE DescriptorHeap::GetGPUHandle(unsigned int index) const
{
    D3D12_GPU_DESCRIPTOR_HANDLE handle = m_heap->GetGPUDescriptorHandleForHeapStart();

    handle.ptr += static_cast<UINT64>(index) * m_descriptorSize;

    return handle;
}

ID3D12DescriptorHeap* DescriptorHeap::GetHeap() const
{
    return m_heap;
}

unsigned int DescriptorHeap::GetIndex(D3D12_CPU_DESCRIPTOR_HANDLE handle) const
{
    if (!m_heap || m_descriptorSize == 0)
    {
        return UINT_MAX;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE start = m_heap->GetCPUDescriptorHandleForHeapStart();

    if (handle.ptr < start.ptr)
    {
        return UINT_MAX;
    }

    SIZE_T offset = handle.ptr - start.ptr;

    if (offset % m_descriptorSize != 0)
    {
        return UINT_MAX;
    }

    unsigned int index = static_cast<unsigned int>(offset / m_descriptorSize);

    if (index >= m_capacity)
    {
        return UINT_MAX;
    }

    return index;
}
