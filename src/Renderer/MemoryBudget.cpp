#include "Renderer/MemoryBudget.h"

#include "Core/Log.h"
#include "Renderer/TextureMemoryAllocator.h"

#include <d3d12.h>
#include <d3dcommon.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

using Microsoft::WRL::ComPtr;

namespace
{
    // Residency priorities by placement class (TextureMemoryAllocator::SetResidencyPriority). Under memory pressure the OS
    // demotes lower priorities first: render targets, depth and acceleration structures are touched every frame, geometry
    // by every ray and raster pass that draws it, sampled textures only where visible; heaps that hold nothing (memory that
    // retired sets returned to the pool) go first.
    constexpr D3D12_RESIDENCY_PRIORITY RenderTargetPriority = D3D12_RESIDENCY_PRIORITY_HIGH;
    constexpr D3D12_RESIDENCY_PRIORITY AccelerationStructurePriority = D3D12_RESIDENCY_PRIORITY_HIGH;
    constexpr D3D12_RESIDENCY_PRIORITY GeometryPriority = static_cast<D3D12_RESIDENCY_PRIORITY>(0x8c000000);
    constexpr D3D12_RESIDENCY_PRIORITY TexturePriority = D3D12_RESIDENCY_PRIORITY_NORMAL;
    constexpr D3D12_RESIDENCY_PRIORITY IdleHeapPriority = D3D12_RESIDENCY_PRIORITY_LOW;

    struct BudgetState
    {
        // Guards everything below except pressure.
        std::mutex mutex;
        bool started = false;
        ComPtr<IDXGIAdapter3> adapter;
        HANDLE budgetEvent = nullptr;
        DWORD budgetCookie = 0;
        bool budgetCookieValid = false;
        std::chrono::steady_clock::time_point nextSample{};
        // Debug: ENGINE_MEMORY_BUDGET_MIB, read at Start (0: DXGI's budget); SetBudgetOverrideForTesting replaces it.
        std::uint64_t budgetOverrideBytes = 0;
        std::uint64_t environmentBudgetOverrideBytes = 0;
        std::uint64_t appliedBudgetOverrideBytes = 0;
        // Testing: SetHeadroomOverrideForTesting; applied by the next Update.
        double headroomOverride = -1.0;
        double appliedHeadroomOverride = -1.0;
        MemoryBudget::Snapshot snapshot;
        std::atomic<MemoryBudget::Pressure> pressure{MemoryBudget::Pressure::None};
        std::atomic<bool> budgetAvailable{false};
        std::atomic<std::uint64_t> warmCacheBytes{0};
        std::array<std::atomic<std::uint64_t>, MemoryBudget::CategoryCount> committedBytes{};
        // Phase C activity (own lock: published from the frame loop, read by the Editor UI).
        std::mutex activityMutex;
        MemoryBudget::WarmCacheActivity warmCacheActivity;
        MemoryBudget::UploadActivity uploadActivity;
        MemoryBudget::TextureStreamingActivity textureStreamingActivity;
    };

    BudgetState& State()
    {
        // Intentionally leaked: read by threads that may outlive static destruction order.
        static BudgetState* state = new BudgetState;
        return *state;
    }

    std::uint64_t ReadBudgetOverrideBytes()
    {
#ifdef NDEBUG
        return 0;
#else
        const char* value = std::getenv("ENGINE_MEMORY_BUDGET_MIB");
        const long long mebibytes = value ? std::atoll(value) : 0;
        return mebibytes > 0 ? static_cast<std::uint64_t>(mebibytes) << 20 : 0;
#endif
    }

    std::string FormatGibibytes(std::uint64_t bytes)
    {
        char text[32];
        std::snprintf(text, sizeof(text), "%.2f GiB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
        return text;
    }

    // The next level from the current one and the headroom (hysteresis: each level has an enter and a leave threshold).
    MemoryBudget::Pressure NextPressure(MemoryBudget::Pressure current, double headroom)
    {
        using MemoryBudget::Pressure;

        if(headroom < MemoryBudget::HardEnterHeadroom)
        {
            return Pressure::Hard;
        }

        if(current == Pressure::Hard && headroom <= MemoryBudget::HardLeaveHeadroom)
        {
            return Pressure::Hard;
        }

        if(headroom < MemoryBudget::SoftEnterHeadroom)
        {
            return Pressure::Soft;
        }

        if(current != Pressure::None && headroom <= MemoryBudget::SoftLeaveHeadroom)
        {
            return Pressure::Soft;
        }

        return Pressure::None;
    }

    // Under the state's lock: one sample of DXGI and Engine's accounting, published to the snapshot and the pressure level.
    void Sample(BudgetState& state)
    {
        using MemoryBudget::Category;
        using TextureMemoryAllocator::BudgetClass;
        MemoryBudget::Snapshot& snapshot = state.snapshot;
        DXGI_QUERY_VIDEO_MEMORY_INFO local{};
        DXGI_QUERY_VIDEO_MEMORY_INFO nonLocal{};
        const bool localValid = state.adapter &&
            SUCCEEDED(state.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local));
        const bool nonLocalValid = state.adapter &&
            SUCCEEDED(state.adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocal));

        snapshot.sampled = true;
        snapshot.budgetOverridden = state.budgetOverrideBytes != 0;
        snapshot.localBudgetBytes = state.budgetOverrideBytes != 0 ? state.budgetOverrideBytes : localValid ? local.Budget : 0;
        snapshot.localUsageBytes = localValid ? local.CurrentUsage : 0;
        snapshot.nonLocalBudgetBytes = nonLocalValid ? nonLocal.Budget : 0;
        snapshot.nonLocalUsageBytes = nonLocalValid ? nonLocal.CurrentUsage : 0;
        snapshot.budgetAvailable = snapshot.localBudgetBytes != 0;
        ++snapshot.samples;

        // Engine's own accounting.
        const TextureMemoryAllocator::BudgetUsage pool = TextureMemoryAllocator::GetBudgetUsage();
        snapshot.poolReservedBytes = pool.reservedBytes;
        snapshot.poolFreeBytes = pool.reservedBytes > pool.liveBytes ? pool.reservedBytes - pool.liveBytes : 0;

        const auto live = [&](BudgetClass budgetClass)
        {
            return pool.classLiveBytes[static_cast<std::size_t>(budgetClass)];
        };

        auto& categories = snapshot.categories;
        categories[static_cast<std::size_t>(Category::RenderTargets)].usedBytes = live(BudgetClass::RenderTargets);
        categories[static_cast<std::size_t>(Category::Textures)].usedBytes = live(BudgetClass::Textures);
        categories[static_cast<std::size_t>(Category::Geometry)].usedBytes = live(BudgetClass::Geometry);
        categories[static_cast<std::size_t>(Category::AccelerationStructures)].usedBytes =
            live(BudgetClass::AccelerationStructures);
        categories[static_cast<std::size_t>(Category::WarmCache)].usedBytes = state.warmCacheBytes.load();
        categories[static_cast<std::size_t>(Category::UploadStaging)].usedBytes = snapshot.nonLocalUsageBytes;
        std::uint64_t counted = pool.reservedBytes;

        for(std::size_t index = 0; index < MemoryBudget::CategoryCount; ++index)
        {
            categories[index].committedBytes = state.committedBytes[index].load(std::memory_order_relaxed);
            counted += categories[index].committedBytes;
        }

        categories[static_cast<std::size_t>(Category::Untracked)].usedBytes =
            snapshot.localUsageBytes > counted ? snapshot.localUsageBytes - counted : 0;

        for(std::size_t index = 0; index < MemoryBudget::CategoryCount; ++index)
        {
            categories[index].budgetBytes = static_cast<std::uint64_t>(
                static_cast<double>(snapshot.localBudgetBytes) * MemoryBudget::CategoryShares[index]);
        }

        categories[static_cast<std::size_t>(Category::UploadStaging)].budgetBytes = snapshot.nonLocalBudgetBytes;

        state.appliedBudgetOverrideBytes = state.budgetOverrideBytes;

        // Pressure from the headroom (or the testing override), with hysteresis.
        snapshot.headroomOverridden = state.headroomOverride >= 0.0;
        state.appliedHeadroomOverride = state.headroomOverride;

        if(snapshot.headroomOverridden)
        {
            snapshot.headroom = state.headroomOverride;
        }
        else if(snapshot.budgetAvailable)
        {
            snapshot.headroom = (static_cast<double>(snapshot.localBudgetBytes) - static_cast<double>(snapshot.localUsageBytes)) /
                static_cast<double>(snapshot.localBudgetBytes);
        }
        else
        {
            snapshot.headroom = 1.0;
        }

        const MemoryBudget::Pressure previous = snapshot.pressure;
        const bool measured = snapshot.headroomOverridden || snapshot.budgetAvailable;
        snapshot.pressure = measured ? NextPressure(previous, snapshot.headroom) : MemoryBudget::Pressure::None;
        state.budgetAvailable.store(measured, std::memory_order_relaxed);
        state.pressure.store(snapshot.pressure, std::memory_order_relaxed);

        if(snapshot.pressure != previous)
        {
            ++snapshot.pressureChanges;
            char headroom[16];
            std::snprintf(headroom, sizeof(headroom), "%.1f%%", snapshot.headroom * 100.0);
            Log::Info(std::string("Video memory pressure: ") + MemoryBudget::PressureName(previous) + " -> " +
                MemoryBudget::PressureName(snapshot.pressure) + " (headroom " + headroom + ", " +
                FormatGibibytes(snapshot.localUsageBytes) + " of " + FormatGibibytes(snapshot.localBudgetBytes) +
                (snapshot.headroomOverridden ? ", testing override" : snapshot.budgetOverridden ? ", Debug budget override" : "") +
                ").");
        }

        // Heap priorities follow what each heap holds; applied here, at the sample rate, never on placement or release.
        TextureMemoryAllocator::ApplyResidencyPriorities();
    }
}

void MemoryBudget::Start(IDXGIFactory4* factory, ID3D12Device* device)
{
    BudgetState& state = State();
    const std::lock_guard lock(state.mutex);

    if(state.started)
    {
        return;
    }

    state.started = true;
    state.snapshot = {};
    state.environmentBudgetOverrideBytes = ReadBudgetOverrideBytes();
    state.budgetOverrideBytes = state.environmentBudgetOverrideBytes;
    state.nextSample = {};

    if(!factory || !device || FAILED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&state.adapter))))
    {
        state.adapter.Reset();
        Log::Warning("Video-memory budget unavailable (no DXGI adapter for the device); only grace periods retire inactive "
            "resources, and at most one inactive NRD group is retained.");
    }

    if(state.adapter)
    {
        state.budgetEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        state.budgetCookieValid = state.budgetEvent &&
            SUCCEEDED(state.adapter->RegisterVideoMemoryBudgetChangeNotificationEvent(state.budgetEvent, &state.budgetCookie));

        if(!state.budgetCookieValid)
        {
            Log::Warning("Video-memory budget change notifications unavailable; the budget is polled only.");
        }
    }

    if(state.budgetOverrideBytes != 0)
    {
        Log::Info("Video-memory budget: Debug override ENGINE_MEMORY_BUDGET_MIB = " +
            std::to_string(state.budgetOverrideBytes >> 20) + " MiB replaces DXGI's local budget.");
    }

    TextureMemoryAllocator::SetResidencyPriority(TextureMemoryAllocator::BudgetClass::RenderTargets, RenderTargetPriority);
    TextureMemoryAllocator::SetResidencyPriority(TextureMemoryAllocator::BudgetClass::AccelerationStructures,
        AccelerationStructurePriority);
    TextureMemoryAllocator::SetResidencyPriority(TextureMemoryAllocator::BudgetClass::Geometry, GeometryPriority);
    TextureMemoryAllocator::SetResidencyPriority(TextureMemoryAllocator::BudgetClass::Textures, TexturePriority);
    TextureMemoryAllocator::SetIdleHeapResidencyPriority(IdleHeapPriority);
}

void MemoryBudget::Stop()
{
    BudgetState& state = State();
    const std::lock_guard lock(state.mutex);

    if(state.budgetCookieValid && state.adapter)
    {
        state.adapter->UnregisterVideoMemoryBudgetChangeNotification(state.budgetCookie);
    }

    if(state.budgetEvent)
    {
        CloseHandle(state.budgetEvent);
    }

    state.budgetEvent = nullptr;
    state.budgetCookieValid = false;
    state.adapter.Reset();
    state.started = false;
    state.snapshot = {};
    state.pressure.store(Pressure::None, std::memory_order_relaxed);
    state.budgetAvailable.store(false, std::memory_order_relaxed);
}

void MemoryBudget::Update()
{
    BudgetState& state = State();
    const auto now = std::chrono::steady_clock::now();
    const std::lock_guard lock(state.mutex);

    if(!state.started)
    {
        return;
    }

    // Auto-reset: a signal since the last check samples now.
    const bool budgetChanged = state.budgetEvent && WaitForSingleObject(state.budgetEvent, 0) == WAIT_OBJECT_0;
    const bool overrideChanged = state.headroomOverride != state.appliedHeadroomOverride ||
        state.budgetOverrideBytes != state.appliedBudgetOverrideBytes;

    if(budgetChanged)
    {
        ++state.snapshot.budgetNotifications;
    }

    if(!budgetChanged && !overrideChanged && state.snapshot.sampled && now < state.nextSample)
    {
        return;
    }

    state.nextSample = now + SampleInterval;
    Sample(state);
}

void MemoryBudget::CountCommitted(ID3D12Resource* resource, Category category)
{
    struct Record
    {
        std::size_t category = 0;
        std::uint64_t bytes = 0;
    };

    D3D12_HEAP_PROPERTIES heap{};
    ComPtr<ID3D12Device> device;
    ComPtr<ID3DDestructionNotifier> notifier;

    if(!resource || FAILED(resource->GetHeapProperties(&heap, nullptr)) || heap.Type != D3D12_HEAP_TYPE_DEFAULT ||
        FAILED(resource->GetDevice(IID_PPV_ARGS(&device))) || FAILED(resource->QueryInterface(IID_PPV_ARGS(&notifier))))
    {
        return;
    }

    const D3D12_RESOURCE_DESC description = resource->GetDesc();
    const std::uint64_t bytes = device->GetResourceAllocationInfo(0, 1, &description).SizeInBytes;

    if(bytes == UINT64_MAX)
    {
        return;
    }

    auto* record = new Record{static_cast<std::size_t>(category), bytes};
    State().committedBytes[record->category].fetch_add(bytes, std::memory_order_relaxed);
    UINT cookie = 0;
    const auto destroyed = [](void* data)
    {
        const auto* entry = static_cast<Record*>(data);
        State().committedBytes[entry->category].fetch_sub(entry->bytes, std::memory_order_relaxed);
        delete entry;
    };

    if(FAILED(notifier->RegisterDestructionCallback(destroyed, record, &cookie)))
    {
        destroyed(record);
    }
}

MemoryBudget::Pressure MemoryBudget::GetPressure()
{
    return State().pressure.load(std::memory_order_relaxed);
}

bool MemoryBudget::IsBudgetAvailable()
{
    return State().budgetAvailable.load(std::memory_order_relaxed);
}

MemoryBudget::Snapshot MemoryBudget::GetSnapshot()
{
    BudgetState& state = State();
    const std::lock_guard lock(state.mutex);
    return state.snapshot;
}

std::uint64_t MemoryBudget::GetCategoryHeadroomBytes(Category category)
{
    BudgetState& state = State();
    const std::lock_guard lock(state.mutex);

    if(!state.snapshot.budgetAvailable)
    {
        return UINT64_MAX;
    }

    const CategoryUsage& usage = state.snapshot.categories[static_cast<std::size_t>(category)];
    return usage.budgetBytes > usage.usedBytes ? usage.budgetBytes - usage.usedBytes : 0;
}

void MemoryBudget::SetHeadroomOverrideForTesting(double headroom)
{
    BudgetState& state = State();
    const std::lock_guard lock(state.mutex);
    state.headroomOverride = headroom < 0.0 ? -1.0 : headroom;
}

void MemoryBudget::SetWarmCacheBytes(std::uint64_t bytes)
{
    State().warmCacheBytes.store(bytes);
}

void MemoryBudget::SetWarmCacheActivity(const WarmCacheActivity& activity)
{
    BudgetState& state = State();
    const std::lock_guard lock(state.activityMutex);
    state.warmCacheActivity = activity;
}

MemoryBudget::WarmCacheActivity MemoryBudget::GetWarmCacheActivity()
{
    BudgetState& state = State();
    const std::lock_guard lock(state.activityMutex);
    return state.warmCacheActivity;
}

void MemoryBudget::SetTextureStreamingActivity(const TextureStreamingActivity& activity)
{
    BudgetState& state = State();
    const std::lock_guard lock(state.activityMutex);
    state.textureStreamingActivity = activity;
}

MemoryBudget::TextureStreamingActivity MemoryBudget::GetTextureStreamingActivity()
{
    BudgetState& state = State();
    const std::lock_guard lock(state.activityMutex);
    return state.textureStreamingActivity;
}

void MemoryBudget::SetUploadActivity(const UploadActivity& activity)
{
    BudgetState& state = State();
    const std::lock_guard lock(state.activityMutex);
    state.uploadActivity = activity;
}

MemoryBudget::UploadActivity MemoryBudget::GetUploadActivity()
{
    BudgetState& state = State();
    const std::lock_guard lock(state.activityMutex);
    return state.uploadActivity;
}

void MemoryBudget::SetBudgetOverrideForTesting(std::uint64_t bytes)
{
    BudgetState& state = State();
    const std::lock_guard lock(state.mutex);
    state.budgetOverrideBytes = bytes != 0 ? bytes : state.environmentBudgetOverrideBytes;
}
