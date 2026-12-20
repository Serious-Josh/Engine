#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

struct ID3D12Device;
struct ID3D12Resource;
struct IDXGIFactory4;

// Memory expansion phase B: Engine's video-memory budget service (Documentation/Rendering/GPU_Memory_Notes.md).
//
// What it does: the renderer calls Update once per frame. A sample is taken at most every SampleInterval, or at once when
// DXGI signals a budget change (RegisterVideoMemoryBudgetChangeNotificationEvent): QueryVideoMemoryInfo for the local and
// non-local segments, and Engine's own accounting by category from TextureMemoryAllocator. Between samples Update is one
// clock comparison and a zero-timeout wait on the notification event, so nothing on the frame path queries DXGI.
//
// Pressure: a level with hysteresis on the local segment's headroom, (budget - usage) / budget. Soft below 10% headroom,
// back to none above 20% (the thresholds NRD and lighting-mode retention always used); hard below 2%, back to soft above
// 10%. Consumers act in this order as pressure rises: drop the warm cache (later phase), defer prefetch loads (later
// phase), retire inactive lighting-mode and denoiser sets before their grace period ends (now), bias mips (phase E).
// Nothing here evicts, waits for the GPU or releases heaps: memory goes back to Engine's pools, never to the OS, so the
// session never frees GPU-used memory (Documentation/Rendering/FgTiming_ManyLight_Switch_Hangs.md).
//
// Budgets: always from DXGI at runtime. Each category's budget is a share of the local budget (CategoryShares); they are
// reported, and the acceleration-structure share bounds what one residency candidate may build. Design target: full quality
// within a 12 GB card's budget; on 8 GB the same shares are smaller and pressure retires inactive sets sooner, without
// paging.
//
// Threads: Start, Stop and Update on the renderer's thread; the getters from any thread.
namespace MemoryBudget
{
    enum class Category : std::uint8_t
    {
        // Render-target, depth and unordered-access textures and the renderer's working buffers (reservoirs, histories,
        // NGX resources placed through Engine's heaps).
        RenderTargets,
        // Sampled textures: material, project and environment textures.
        Textures,
        // Uploaded buffers: mesh vertex and index data, mesh arenas, tables.
        Geometry,
        // BLAS and TLAS results and their scratch memory.
        AccelerationStructures,
        // Kept-but-unused data that can be dropped first under pressure: the scene catalogs' warm caches (meshes and
        // materials no loaded level references, memory expansion phase C). Its bytes are also counted in Textures and
        // Geometry; its budget is the cap the warm caches keep to (none under pressure).
        WarmCache,
        // CPU-visible memory: the non-local segment's usage (upload rings, readbacks, staging).
        UploadStaging,
        // Local usage outside Engine's heaps: committed resources (NGX, swap chain, small textures), driver memory.
        Untracked,
        Count
    };

    inline constexpr std::size_t CategoryCount = static_cast<std::size_t>(Category::Count);

    enum class Pressure : std::uint8_t
    {
        None,
        Soft,
        Hard
    };

    // Hysteresis thresholds on the local segment's headroom fraction.
    inline constexpr double SoftEnterHeadroom = 0.10;
    inline constexpr double SoftLeaveHeadroom = 0.20;
    inline constexpr double HardEnterHeadroom = 0.02;
    inline constexpr double HardLeaveHeadroom = 0.10;

    inline constexpr std::chrono::milliseconds SampleInterval{250};

    // Each category's share of the local budget (UploadStaging uses the non-local budget instead; WarmCache's share is a cap
    // within Textures and Geometry, not an addition). The shares leave room for the untracked remainder: NGX, the swap chain
    // and driver allocations.
    inline constexpr std::array<double, CategoryCount> CategoryShares{0.35, 0.20, 0.15, 0.15, 0.10, 0.0, 0.15};

    struct CategoryUsage
    {
        std::uint64_t usedBytes = 0;
        std::uint64_t budgetBytes = 0;
        // Streaming phase 1 (p1-09): committed resources of this category, outside Engine's heaps (CountCommitted). Reported
        // beside usedBytes, which streaming and residency decide by; not part of Untracked any more.
        std::uint64_t committedBytes = 0;
    };

    struct Snapshot
    {
        // False until the first sample after Start (and after Stop).
        bool sampled = false;
        // DXGI reported a local budget (or the Debug budget override replaced it).
        bool budgetAvailable = false;
        // Debug: ENGINE_MEMORY_BUDGET_MIB replaced DXGI's local budget.
        bool budgetOverridden = false;
        // Testing: a headroom fraction replaced the measured one.
        bool headroomOverridden = false;
        std::uint64_t localBudgetBytes = 0;
        std::uint64_t localUsageBytes = 0;
        std::uint64_t nonLocalBudgetBytes = 0;
        std::uint64_t nonLocalUsageBytes = 0;
        // Engine's heaps (TextureMemoryAllocator): reserved, and the part no live resource uses (free or pending reuse).
        std::uint64_t poolReservedBytes = 0;
        std::uint64_t poolFreeBytes = 0;
        double headroom = 1.0;
        Pressure pressure = Pressure::None;
        std::array<CategoryUsage, CategoryCount> categories{};
        std::uint64_t samples = 0;
        std::uint64_t budgetNotifications = 0;
        std::uint64_t pressureChanges = 0;
    };

    // Renderer thread, after the device exists. Finds the adapter by the device's LUID and registers for budget changes.
    void Start(IDXGIFactory4* factory, ID3D12Device* device);
    // Renderer thread, before the device is destroyed.
    void Stop();

    // Renderer thread, once per frame, before the frame's resource decisions.
    void Update();

    Pressure GetPressure();
    // False without a DXGI budget: then only grace periods retire anything.
    bool IsBudgetAvailable();
    Snapshot GetSnapshot();
    // The category's budget minus its use at the last sample (0 when over budget); UINT64_MAX without a budget.
    std::uint64_t GetCategoryHeadroomBytes(Category category);

    // Any thread: a committed default-heap resource counts in its category until D3D12 destroys it (a destruction callback, so
    // owners need no bookkeeping). Accounting only. Ignored for other heap types. Call once per resource, after creating it:
    // the cloud and weather volumes, mist textures, and the textures and targets TextureMemoryAllocator declined.
    void CountCommitted(ID3D12Resource* resource, Category category);

    // Any thread: the bytes the warm caches hold now (reported as the WarmCache category's use at the next sample).
    void SetWarmCacheBytes(std::uint64_t bytes);

    // Memory expansion phase C: activity the Memory Profiler's Budget section shows beside the categories, published by
    // their owners once per frame (any thread; read with a copy).
    struct WarmCacheActivity
    {
        bool active = false;
        std::size_t levels = 0;
        std::size_t meshes = 0;
        std::size_t materials = 0;
        std::uint64_t bytes = 0;
        std::uint64_t limitBytes = 0;
        std::uint64_t hits = 0;
        std::uint64_t misses = 0;
        std::uint64_t evictions = 0;
        std::uint64_t evictedBytes = 0;
        std::size_t blocked = 0;
    };
    struct UploadActivity
    {
        bool copyQueue = false;
        std::uint64_t budgetBytesPerFrame = 0;
        std::uint64_t lastFrameBytes = 0;
        std::uint64_t backlogBytes = 0;
        std::size_t backlogUploads = 0;
        std::size_t awaitingFinish = 0;
        std::uint64_t ringUsedBytes = 0;
        std::uint64_t ringCapacityBytes = 0;
        std::uint64_t copySubmissions = 0;
        std::uint64_t totalBytes = 0;
    };
    // Memory expansion phase E: texture mip streaming (FileSceneMipStreaming.cpp).
    struct TextureStreamingActivity
    {
        bool enabled = false;
        std::size_t streamed = 0;
        std::size_t reduced = 0;
        std::uint64_t residentBytes = 0;
        std::uint64_t fullBytes = 0;
        std::size_t pendingGrows = 0;
        std::size_t pendingShrinks = 0;
        std::size_t awaitingPublication = 0;
        std::size_t swapsLastFrame = 0;
        std::uint64_t grows = 0;
        std::uint64_t shrinks = 0;
        std::size_t biased = 0;
        unsigned int maximumBias = 0;
        std::uint64_t feedbackSerial = 0;
        std::size_t refining = 0; // On screen and waiting for (or loading) finer levels.
    };
    void SetTextureStreamingActivity(const TextureStreamingActivity& activity);
    TextureStreamingActivity GetTextureStreamingActivity();
    void SetWarmCacheActivity(const WarmCacheActivity& activity);
    WarmCacheActivity GetWarmCacheActivity();
    void SetUploadActivity(const UploadActivity& activity);
    UploadActivity GetUploadActivity();

    // Testing only: a headroom fraction used instead of the measured one (negative: measure). A change is applied at the next
    // Update, which samples at once.
    void SetHeadroomOverrideForTesting(double headroom);
    // Testing only: a local budget used instead of DXGI's (0: DXGI's, or ENGINE_MEMORY_BUDGET_MIB in Debug), so the measured
    // usage meets a smaller budget. Applied like the headroom override.
    void SetBudgetOverrideForTesting(std::uint64_t bytes);

    constexpr const char* CategoryName(Category category)
    {
        switch(category)
        {
            case Category::RenderTargets:
                return "Render targets";
            case Category::Textures:
                return "Textures";
            case Category::Geometry:
                return "Geometry";
            case Category::AccelerationStructures:
                return "Acceleration structures";
            case Category::WarmCache:
                return "Warm cache";
            case Category::UploadStaging:
                return "Upload / staging";
            case Category::Untracked:
                return "Untracked";
            case Category::Count:
                break;
        }

        return "Unknown";
    }

    constexpr const char* PressureName(Pressure pressure)
    {
        switch(pressure)
        {
            case Pressure::None:
                return "none";
            case Pressure::Soft:
                return "soft";
            case Pressure::Hard:
                return "hard";
        }

        return "unknown";
    }
}
