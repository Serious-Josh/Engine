#include "Renderer/RayTracing/OpacityMicromapCache.h"

#include "Core/Log.h"
#include "Platform/Windows/AtomicFileWrite.h"
#include "Renderer/Mesh.h"
#include "Renderer/RayTracing/BLASMemoryPool.h"
#include "Renderer/RayTracing/BottomLevelAccelerationStructure.h"
#include "Debug/MemoryReleaseLog.h"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>
#include <string_view>
#include <tuple>

#if defined(ENGINE_HAS_NVAPI)
#include <dxgi1_4.h>
#include <nvapi.h>
#endif

using Microsoft::WRL::ComPtr;

namespace
{
    constexpr std::uint32_t MaximumSubdivisionLevel = 9;
    // A mesh's coarser levels are drawn small, and their large triangles would fill the scene budget at full subdivision.
    constexpr std::uint32_t CoarseSubdivisionLevel = 5;
    // FW6 sizing: ENGINE_PTS_OMMSCALE=<texels per micro-triangle edge> (default 2; smaller = finer micromaps, fewer unknown
    // micro-triangles left to the alpha test). Part of the cache key, so a changed value bakes again.
    const float DynamicSubdivisionScale = [] {
        const char* value = std::getenv("ENGINE_PTS_OMMSCALE");
        const float scale = value && *value ? static_cast<float>(std::atof(value)) : 2.0f;
        return scale > 0.0f ? scale : 2.0f;
    }();
    constexpr std::uint64_t SceneBudgetBytes = 64ull << 20;
    constexpr std::uint64_t SceneWarningBytes = 32ull << 20;
    // Per submission: bounded work so a scene with many masked meshes spreads its first bakes over frames.
    constexpr std::size_t KeysPerList = 8;
    constexpr std::size_t BakesPerList = 4;
    constexpr std::size_t BuildsPerList = 8;
    // A list takes no further build once it has this many triangles: the frame queue runs it between two frames.
    constexpr std::size_t BuildTrianglesPerList = 150'000;
    // With workers (below): no further step is recorded in a frame once recording took this long.
    constexpr double RecordMilliseconds = 1.0;

    // The buffers a step needs are created and released on workers: the driver can make either wait for milliseconds, which made
    // every second frame long after a level with foliage arrived. ENGINE_OMM_WORKERS=0: on the render thread, as before.
    bool WorkersEnabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_OMM_WORKERS");
            return !value || value[0] != '0';
        }();
        return enabled;
    }
    constexpr std::uint16_t FourState = 2; // OC1_4_STATE (SDK, NVAPI and D3D12 agree)
    constexpr char FileMagic[4] = {'E', 'O', 'M', 'M'};
    constexpr std::uint32_t FileVersion = 1;
    // Part of every key: a change here (or in the SDK version) bakes again.
    constexpr std::string_view KeyVersion =
        "Engine OMM M5 v1; NVIDIA OMM SDK 1.10 GPU baker; 4-state; wrap bilinear mip 0, channel r; opacity*alpha>=cutoff";

    using Digest = std::array<unsigned char, 32>;

    class Hasher
    {
    public:
        Hasher()
        {
            m_valid = BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &m_hash, nullptr, 0, nullptr, 0, 0) >= 0;
        }

        ~Hasher()
        {
            if(m_hash)
            {
                BCryptDestroyHash(m_hash);
            }
        }

        void Add(const void* data, std::size_t bytes)
        {
            const auto* cursor = static_cast<const unsigned char*>(data);

            while(m_valid && bytes > 0)
            {
                const ULONG part = static_cast<ULONG>((std::min<std::size_t>)(bytes, 1u << 30));
                m_valid = BCryptHashData(m_hash, const_cast<PUCHAR>(cursor), part, 0) >= 0;
                cursor += part;
                bytes -= part;
            }
        }

        template<class Value>
        void AddValue(const Value& value)
        {
            Add(&value, sizeof(value));
        }

        bool Finish(Digest& digest)
        {
            m_valid = m_valid && BCryptFinishHash(m_hash, digest.data(), static_cast<ULONG>(digest.size()), 0) >= 0;
            return m_valid;
        }

    private:
        BCRYPT_HASH_HANDLE m_hash = nullptr;
        bool m_valid = false;
    };

    std::string Hex(const Digest& digest)
    {
        constexpr char digits[] = "0123456789abcdef";
        std::string text;

        for(const unsigned char byte : digest)
        {
            text.push_back(digits[byte >> 4]);
            text.push_back(digits[byte & 15]);
        }

        return text;
    }

    std::uint32_t FloatBits(float value)
    {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        return bits;
    }

    // A material's texture coordinate transform as two key words: (tiling u, tiling v) and (offset u, offset v).
    std::pair<std::uint64_t, std::uint64_t> UvTransformKey(const OpacityMicromapCache::MaterialInput& material)
    {
        return {(static_cast<std::uint64_t>(FloatBits(material.uvTransform[0])) << 32) | FloatBits(material.uvTransform[1]),
            (static_cast<std::uint64_t>(FloatBits(material.uvTransform[2])) << 32) | FloatBits(material.uvTransform[3])};
    }

    ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device* device, std::uint64_t bytes, D3D12_HEAP_TYPE heap,
        D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE)
    {
        D3D12_HEAP_PROPERTIES properties{};
        properties.Type = heap;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        description.Width = (std::max)(bytes, std::uint64_t{256});
        description.Height = 1;
        description.DepthOrArraySize = 1;
        description.MipLevels = 1;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        description.Flags = flags;
        ComPtr<ID3D12Resource> resource;

        if(FAILED(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description, state, nullptr,
            IID_PPV_ARGS(&resource))))
        {
            return nullptr;
        }

        MemoryReleaseLog::Watch(resource.Get(), "Opacity micromaps");
        return resource;
    }

    ComPtr<ID3D12Resource> Upload(ID3D12Device* device, const void* data, std::size_t bytes)
    {
        auto buffer = CreateBuffer(device, bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped = nullptr;

        if(!buffer || FAILED(buffer->Map(0, nullptr, &mapped)))
        {
            return nullptr;
        }

        if(bytes > 0)
        {
            std::memcpy(mapped, data, bytes);
        }

        buffer->Unmap(0, nullptr);
        return buffer;
    }

#if defined(ENGINE_HAS_NVAPI)
    std::vector<NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_USAGE_COUNT> ArrayUsageCounts(
        const std::vector<RayTracingOpacityMicromapUsage>& usages)
    {
        std::vector<NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_USAGE_COUNT> counts;

        for(const auto& usage : usages)
        {
            counts.push_back({usage.count, usage.subdivisionLevel,
                static_cast<NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT>(usage.format)});
        }

        return counts;
    }

    // `counts` must outlive the result.
    NVAPI_D3D12_BUILD_RAYTRACING_OPACITY_MICROMAP_ARRAY_INPUTS DescribeArray(
        const std::vector<NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_USAGE_COUNT>& counts, ID3D12Resource& data, ID3D12Resource& descs)
    {
        NVAPI_D3D12_BUILD_RAYTRACING_OPACITY_MICROMAP_ARRAY_INPUTS inputs{};
        inputs.flags = NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_BUILD_FLAG_PREFER_FAST_TRACE;
        inputs.numOMMUsageCounts = static_cast<NvU32>(counts.size());
        inputs.pOMMUsageCounts = counts.data();
        inputs.inputBuffer = data.GetGPUVirtualAddress();
        inputs.perOMMDescs = {descs.GetGPUVirtualAddress(), sizeof(OpacityMicromapBaker::MicromapDesc)};
        return inputs;
    }

    // Zero sizes on failure.
    NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_PREBUILD_INFO ArrayPrebuildInfo(ID3D12Device5* device,
        const NVAPI_D3D12_BUILD_RAYTRACING_OPACITY_MICROMAP_ARRAY_INPUTS& inputs)
    {
        NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_PREBUILD_INFO info{};
        NVAPI_GET_RAYTRACING_OPACITY_MICROMAP_ARRAY_PREBUILD_INFO_PARAMS parameters{};
        parameters.version = NVAPI_GET_RAYTRACING_OPACITY_MICROMAP_ARRAY_PREBUILD_INFO_PARAMS_VER;
        parameters.pDesc = &inputs;
        parameters.pInfo = &info;

        if(NvAPI_D3D12_GetRaytracingOpacityMicromapArrayPrebuildInfo(device, &parameters) != NVAPI_OK)
        {
            info = {};
        }

        return info;
    }
#endif

    D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after,
        UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = subresource;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        return barrier;
    }

    bool Readable(D3D12_RESOURCE_STATES state)
    {
        return (state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) != 0;
    }

    // The SDK's test is "texel > cutoff is opaque"; Engine's is opacity * texel >= cutoff (MaterialAlphaTest.hlsli).
    float SdkCutoff(float cutoff, float geometryOpacity)
    {
        return std::nextafter(cutoff / geometryOpacity, -std::numeric_limits<float>::infinity());
    }
}

struct OpacityMicromapCache::Entry
{
    enum class Step
    {
        Queued,
        KeyPending,
        // H1: the key's digest and cache file on a worker (keyHash).
        KeyHashing,
        Keyed,
        BakePending,
        Loaded,
        BuildPending,
        Built,          // built, compacted size known: the compacting copy is recorded next
        CompactPending,
        Ready,
        Failed,
    };

    using Kind = SubmeshKind;

    struct Submesh
    {
        std::uint32_t firstIndex = 0;
        std::uint32_t indexCount = 0;
        Kind kind = Kind::Opaque;
        std::int32_t uniformIndex = -2;
        std::size_t texture = 0;
        float sdkCutoff = 0.5f;
        float opacityCutoff = 0.5f;
        float geometryOpacity = 1.0f;
    };

    struct TextureInput
    {
        ID3D12Resource* resource = nullptr;
        Texture::Dependency lease;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT rows = 0;
        UINT64 rowBytes = 0;
    };

    std::vector<std::uint64_t> identity;
    const Mesh* mesh = nullptr;
    const BottomLevelAccelerationStructure* shared = nullptr;
    float boundingRadius = 0.0f;

    // Inputs, kept alive while any step may read them.
    ComPtr<ID3D12Resource> vertexBuffer;
    ComPtr<ID3D12Resource> indexBuffer;
    Mesh::GeometryLease geometryLease;
    D3D12_RESOURCE_STATES vertexState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES indexState = D3D12_RESOURCE_STATE_COMMON;
    std::uint64_t vertexOffset = 0;
    std::uint64_t indexOffset = 0;
    std::uint32_t vertexStride = 0;
    std::uint32_t vertexCount = 0;
    std::uint32_t indexCount = 0;
    std::uint32_t uvOffset = 0;
    std::vector<Submesh> submeshes;
    std::vector<TextureInput> textures;

    Step step = Step::Queued;
    // The key's inputs, summarized for the log.
    std::string inputs;
    // Ready without a BLAS: every masked submesh uniformly solid (Answer::opaque).
    bool opaque = false;
    // Ready without a BLAS: every submesh uniformly transparent (Answer::transparent).
    bool transparent = false;
    // Ready once its cache file exists (Acquire's bakeOnly).
    bool bakeOnly = false;
    std::uint64_t lastAcquired = 0;
    // P-17: the partial pass that last acquired it (EndPartialAcquire).
    std::uint64_t lastPartial = 0;
    std::uint64_t pendingFence = 0;

    // Key step. The readback buffer while a worker creates it (the job shares it, so nothing waits when the entry goes first).
    struct KeyBuffer
    {
        ComPtr<ID3D12Resource> resource;
    };

    std::shared_ptr<KeyBuffer> keyBuffer;
    JobPool::Handle keyBufferJob;
    ComPtr<ID3D12Resource> keyReadback;
    std::uint64_t keyVertexBytes = 0;
    std::uint64_t keyIndexBytes = 0;
    std::vector<std::uint64_t> keyTextureOffsets;
    Digest inputDigest{};
    Digest key{};
    // H1: reads keyReadback (mapped until it completes); declared after it, so its destruction waits before the readback goes.
    std::future<KeyHash> keyHash;
    std::uint32_t initialLevel = MaximumSubdivisionLevel;
    std::uint32_t level = MaximumSubdivisionLevel;

    // Bake step.
    std::vector<std::unique_ptr<OpacityMicromapBaker::Job>> jobs;
    std::vector<std::size_t> jobSubmeshes;

    // The merged micromaps (from the bake or the disk).
    std::vector<OpacityMicromapBaker::MicromapDesc> descs;
    std::vector<std::int32_t> indices;
    std::vector<std::uint8_t> data;
    std::uint64_t unknownMicroTriangles = 0;
    std::uint64_t knownMicroTriangles = 0;

    // The build's inputs, made on a worker once the micromaps are loaded: counting them and filling the upload buffers takes
    // milliseconds for a tree.
    struct BuildInputs
    {
        std::vector<RayTracingOpacityMicromapUsage> arrayUsage;
        std::vector<RayTracingOpacityMicromapUsage> blasUsage;
        ComPtr<ID3D12Resource> data;
        ComPtr<ID3D12Resource> descs;
        ComPtr<ID3D12Resource> indices;
        // With workers: the array's size and the buffers its build and compaction need.
        std::uint64_t arrayBytes = 0;
        ComPtr<ID3D12Resource> scratch;
        ComPtr<ID3D12Resource> compactedSize;
        ComPtr<ID3D12Resource> compactedSizeReadback;
    };

    std::unique_ptr<BuildInputs> buildInputs;
    // Reads descs, indices and data and writes buildInputs until it finished (nothing else touches them meanwhile).
    JobPool::Handle buildInputsJob;
    bool buildInputsStarted = false;

    // Build step and result.
    std::vector<ComPtr<ID3D12Resource>> buildResources;
    std::shared_ptr<const BLASMemoryAllocation> array;
    std::uint64_t arrayBytes = 0;
    RayTracingOpacityMicromapAttachment attachment;
    // Foliage wind: the attachment's index buffer, kept past the build for wind poses' builds and refits (Answer).
    ComPtr<ID3D12Resource> micromapIndices;
    std::unique_ptr<BottomLevelAccelerationStructure> blas;
    std::uint64_t blasBytes = 0;
    // Compaction: the build's compacted size (read back), then the compacted copy until its list completed.
    ComPtr<ID3D12Resource> compactedSizeReadback;
    std::uint64_t compactedBytes = 0;
    std::shared_ptr<const BLASMemoryAllocation> compacted;

    // Retirement: 0 waiting for the next frame submission, 1 waiting for retireFence.
    int retirePhase = 0;
    std::uint64_t retireFence = 0;

    void FinishBuildInputsJob()
    {
        if(buildInputsStarted)
        {
            buildInputsJob.Cancel();
            buildInputsJob.Wait();
            buildInputsStarted = false;
        }
    }

    ~Entry()
    {
        FinishBuildInputsJob();

        if(blas)
        {
            blas->Shutdown();
        }
    }
};

OpacityMicromapCache::Answer OpacityMicromapCache::AnswerOf(const Entry& entry)
{
    if(entry.step != Entry::Step::Ready || entry.bakeOnly)
    {
        return {};
    }

    if(entry.opaque || entry.transparent)
    {
        return {nullptr, entry.opaque, entry.transparent, nullptr, {}, nullptr};
    }

    return {entry.blas.get(), false, false, entry.array, entry.attachment, entry.micromapIndices};
}

OpacityMicromapCache::OpacityMicromapCache() = default;

OpacityMicromapCache::~OpacityMicromapCache() = default;

bool OpacityMicromapCache::Initialize(ID3D12Device5* device, ID3D12CommandQueue* queue, BLASMemoryPool* pool)
{
    Shutdown();

    if(const char* value = std::getenv("ENGINE_OMM"); value && std::strcmp(value, "0") == 0)
    {
        Log::Info("Opacity micromaps: off (ENGINE_OMM=0); masked instances use the exact alpha test.");
        return false;
    }

    if(!device || !queue)
    {
        return false;
    }

    if(FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocator.Get(), nullptr,
            IID_PPV_ARGS(&m_list))) || FAILED(m_list->Close()) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence))))
    {
        Log::Error("Opacity micromaps: command objects could not be created; masked instances use the exact alpha test.");
        Shutdown();
        return false;
    }

    m_allocator->SetName(L"Opacity micromap cache");
    m_list->SetName(L"Opacity micromap cache");
    m_device = device;
    m_queue = queue;
    m_pool = pool;
    std::string reason;

    if(m_baker.Initialize(device, reason))
    {
        Log::Info("Opacity micromaps: on (NVIDIA OMM SDK " + m_baker.GetVersion() + " GPU baker, 4-state, level cap " +
            std::to_string(MaximumSubdivisionLevel) + ", scene budget 64 MiB).");
    }
    else
    {
        Log::Info("Opacity micromaps: on, baker unavailable (" + reason + "): only cached micromaps are used.");
    }

    m_enabled = true;
    ++m_revision;
    ++m_fullRevision;
    return true;
}

void OpacityMicromapCache::Shutdown()
{
    ReleaseEntries();
    FinishWrites();
    m_baker.Shutdown();
    m_list.Reset();
    m_allocator.Reset();
    m_fence.Reset();
    m_queue.Reset();
    m_device.Reset();
    m_pool = nullptr;
    m_listInFlight = false;
    m_enabled = false;
    m_materials.clear();
}

void OpacityMicromapCache::SetCacheDirectory(std::filesystem::path directory)
{
    m_cacheDirectory = std::move(directory);
}

void OpacityMicromapCache::SetMaterials(std::vector<MaterialInput> materials)
{
    auto signature = [](const MaterialInput& material)
    {
        return std::tuple(material.masked, material.forward, material.cutout, material.noMicromap,
            material.masked ? material.texture : nullptr,
            material.masked ? FloatBits(material.opacityCutoff) : 0u, material.masked ? FloatBits(material.geometryOpacity) : 0u,
            material.masked ? UvTransformKey(material) : std::pair<std::uint64_t, std::uint64_t>{});
    };

    // P-17: a table of the same size whose changes are signatures (a masked texture arriving, one at a time while a scene
    // loads) changes only the answers for meshes drawn with those materials; anything else changes every answer.
    const bool resized = materials.size() != m_materials.size();
    std::vector<unsigned int> changed;

    for(std::size_t index = 0; !resized && index < materials.size(); ++index)
    {
        if(signature(materials[index]) != signature(m_materials[index]))
        {
            changed.push_back(static_cast<unsigned int>(index));
        }
    }

    m_materials = std::move(materials);

    if(resized)
    {
        ++m_revision;
        ++m_fullRevision;
    }
    else if(!changed.empty())
    {
        ++m_revision;
        m_changedMaterials.insert(m_changedMaterials.end(), changed.begin(), changed.end());
    }
}

void OpacityMicromapCache::BeginAcquire()
{
    ++m_acquirePass;
}

bool OpacityMicromapCache::CanBakeToDisk() const
{
    return m_enabled && m_baker.IsAvailable() && !m_cacheDirectory.empty();
}

OpacityMicromapCache::Answer OpacityMicromapCache::Acquire(const Mesh& mesh,
    const BottomLevelAccelerationStructure* sharedBottomLevel, std::span<const unsigned int> slotMaterials, bool bakeOnly)
{
    if(!m_enabled || !sharedBottomLevel || sharedBottomLevel->GetGPUAddress() == 0 || mesh.IsThreadCell() ||
        !mesh.IsIndexed() || mesh.GetIndexFormat() != DXGI_FORMAT_R32_UINT)
    {
        return {};
    }

    // The in-memory identity: mesh, its registry BLAS, and each slot's masked signature. The registry BLAS by identity, not
    // address: M6 donation moves its result (a geometry rebuild retires the mesh's entries, InvalidateMesh).
    std::vector<std::uint64_t> key;
    key.reserve(2 + slotMaterials.size() * 5);
    key.push_back(reinterpret_cast<std::uintptr_t>(&mesh));
    key.push_back(reinterpret_cast<std::uintptr_t>(sharedBottomLevel));

    // F4 Cutout shadows: a Cutout material bakes its opacity only where the whole slot list is forward (MaterialInput).
    const bool allForward = !slotMaterials.empty() && std::all_of(slotMaterials.begin(), slotMaterials.end(),
        [&](unsigned int material) { return material < m_materials.size() && m_materials[material].forward; });

    for(const unsigned int material : slotMaterials)
    {
        if(material >= m_materials.size() || !m_materials[material].masked)
        {
            key.push_back(0);
            continue;
        }

        const MaterialInput& input = m_materials[material];

        if(input.noMicromap)
        {
            key.push_back(3);
            continue;
        }

        if(input.cutout && !allForward)
        {
            key.push_back(2);
            continue;
        }

        key.push_back(1 + reinterpret_cast<std::uintptr_t>(input.texture));
        key.push_back((static_cast<std::uint64_t>(FloatBits(input.opacityCutoff)) << 32) | FloatBits(input.geometryOpacity));
        const auto [tiling, offset] = UvTransformKey(input);
        key.push_back(tiling);
        key.push_back(offset);
    }

    if(bakeOnly)
    {
        key.push_back(4);
    }

    if(auto found = m_entries.find(key); found != m_entries.end())
    {
        Entry& entry = *found->second;
        entry.lastAcquired = m_acquirePass;
        entry.lastPartial = m_partialPass;
        return AnswerOf(entry);
    }

    // A new entry: snapshot the inputs (the material table and the mesh as published now).
    auto entry = std::make_unique<Entry>();
    entry->identity = key;
    entry->bakeOnly = bakeOnly;
    entry->mesh = &mesh;
    entry->initialLevel = mesh.GetLevelID() != 0 ? CoarseSubdivisionLevel : MaximumSubdivisionLevel;
    entry->shared = sharedBottomLevel;
    entry->boundingRadius = sharedBottomLevel->GetBoundingRadius();
    entry->lastAcquired = m_acquirePass;
    entry->lastPartial = m_partialPass;
    bool eligible = false;
    bool anyMasked = false;

    for(const VertexAttribute& attribute : mesh.GetVertexLayout().GetAttributes())
    {
        if(std::string_view(attribute.semantic ? attribute.semantic : "") == "TEXCOORD" && attribute.semanticIndex == 0 &&
            attribute.type == VertexAttributeType::Float2)
        {
            entry->uvOffset = attribute.offset;
            eligible = true;
            break;
        }
    }

    entry->vertexBuffer = mesh.GetVertexBufferResource();
    entry->indexBuffer = mesh.GetIndexBufferResource();
    entry->geometryLease = mesh.GetGeometryLease();
    entry->vertexState = mesh.GetVertexBufferState();
    entry->indexState = mesh.GetIndexBufferState();
    entry->vertexStride = mesh.GetVertexStride();
    entry->vertexCount = static_cast<std::uint32_t>(mesh.GetVertexCount());
    entry->indexCount = static_cast<std::uint32_t>(mesh.GetIndexCount());
    eligible = eligible && entry->vertexBuffer && entry->indexBuffer && Readable(entry->vertexState) &&
        Readable(entry->indexState) && entry->vertexCount > 0 && entry->indexCount > 0 && entry->indexCount % 3 == 0 &&
        mesh.GetVertexCount() <= UINT32_MAX && mesh.GetIndexCount() <= UINT32_MAX;

    if(eligible)
    {
        entry->vertexOffset = mesh.GetVertexBufferAddress() - entry->vertexBuffer->GetGPUVirtualAddress();
        entry->indexOffset = mesh.GetIndexBufferAddress() - entry->indexBuffer->GetGPUVirtualAddress();
        eligible = entry->indexOffset % 4 == 0 && (entry->vertexOffset + entry->uvOffset) % 4 == 0 &&
            entry->vertexOffset + static_cast<std::uint64_t>(entry->vertexCount) * entry->vertexStride <=
                entry->vertexBuffer->GetDesc().Width &&
            entry->indexOffset + static_cast<std::uint64_t>(entry->indexCount) * 4 <= entry->indexBuffer->GetDesc().Width;
    }

    const MeshMetadata& metadata = mesh.GetMetadata();

    for(const MeshSubmesh& source : metadata.submeshes)
    {
        if(!eligible)
        {
            break;
        }

        Entry::Submesh submesh;
        submesh.firstIndex = source.firstIndex;
        submesh.indexCount = source.indexCount;
        const unsigned int material = source.materialSlot < slotMaterials.size() ? slotMaterials[source.materialSlot] :
            UINT_MAX;

        if(material < m_materials.size() && m_materials[material].noMicromap)
        {
            // P-03 path-traced glass: no micromap for the mesh (MaterialInput::noMicromap).
            eligible = false;
        }
        else if(material < m_materials.size() && m_materials[material].cutout && !allForward)
        {
            // F4 Cutout shadows in a mixed mesh: undecided (fully unknown transparent), so every ray runs the alpha test.
            anyMasked = true;
            submesh.kind = Entry::Kind::Uniform;
            submesh.uniformIndex = -3;
        }
        else if(material < m_materials.size() && m_materials[material].masked)
        {
            const MaterialInput& input = m_materials[material];
            anyMasked = true;
            submesh.opacityCutoff = input.opacityCutoff;
            submesh.geometryOpacity = input.geometryOpacity;

            const SubmeshRule rule = MaskedSubmeshRule(input.opacityCutoff, input.geometryOpacity, input.texture != nullptr);
            submesh.kind = rule.kind;
            submesh.uniformIndex = rule.uniformIndex;
            submesh.sdkCutoff = rule.sdkCutoff;

            if(input.textureUnresolved || (rule.kind == Entry::Kind::Textured && !Readable(input.textureState)))
            {
                eligible = false;
            }
            else if(rule.kind == Entry::Kind::Textured)
            {
                const auto existing = std::find_if(entry->textures.begin(), entry->textures.end(),
                    [&](const Entry::TextureInput& texture) { return texture.resource == input.texture; });
                submesh.texture = static_cast<std::size_t>(existing - entry->textures.begin());

                if(existing == entry->textures.end())
                {
                    Entry::TextureInput texture;
                    texture.resource = input.texture;
                    texture.lease = input.lease;
                    texture.state = input.textureState;
                    entry->textures.push_back(std::move(texture));
                }
            }
        }

        entry->submeshes.push_back(submesh);
    }

    if(!eligible || !anyMasked || entry->submeshes.empty())
    {
        entry->step = Entry::Step::Failed;
    }
    else if(std::all_of(entry->submeshes.begin(), entry->submeshes.end(),
                [](const Entry::Submesh& submesh) { return submesh.kind != Entry::Kind::Textured && submesh.uniformIndex == -2; }))
    {
        // Uniformly solid (typically a masked material whose opacity texture is not published yet): nothing to bake.
        entry->step = Entry::Step::Ready;
        entry->opaque = true;
        entry->vertexBuffer.Reset();
        entry->indexBuffer.Reset();
        entry->geometryLease = {};
    }
    else if(std::all_of(entry->submeshes.begin(), entry->submeshes.end(),
                [](const Entry::Submesh& submesh) { return submesh.kind == Entry::Kind::Uniform && submesh.uniformIndex == -1; }))
    {
        // Uniformly transparent: hidden from rays, nothing to bake. Reading each such mesh back and building it a second BLAS made
        // long frames while a Level with much glassware streamed in.
        entry->step = Entry::Step::Ready;
        entry->transparent = true;
        entry->vertexBuffer.Reset();
        entry->indexBuffer.Reset();
        entry->geometryLease = {};
    }

    const Answer answer = AnswerOf(*entry);
    m_entries.emplace(std::move(key), std::move(entry));
    return answer;
}

void OpacityMicromapCache::EndAcquire()
{
    for(auto it = m_entries.begin(); it != m_entries.end();)
    {
        if(it->second->lastAcquired != m_acquirePass)
        {
            Retire(std::move(it->second));
            it = m_entries.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void OpacityMicromapCache::EndPartialAcquire(const std::unordered_set<const Mesh*>& meshes)
{
    for(auto it = m_entries.begin(); it != m_entries.end();)
    {
        if(it->second->lastPartial != m_partialPass && meshes.contains(it->second->mesh))
        {
            Retire(std::move(it->second));
            it = m_entries.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void OpacityMicromapCache::InvalidateMesh(const Mesh* mesh)
{
    bool removed = false;

    for(auto it = m_entries.begin(); it != m_entries.end();)
    {
        if(it->second->mesh == mesh)
        {
            Retire(std::move(it->second));
            it = m_entries.erase(it);
            removed = true;
        }
        else
        {
            ++it;
        }
    }

    if(removed)
    {
        ++m_revision;
        ++m_fullRevision;
    }
}

void OpacityMicromapCache::Retire(std::unique_ptr<Entry> entry)
{
    if(entry)
    {
        entry->retirePhase = 0;
        entry->retireFence = 0;
        m_retired.push_back(std::move(entry));
    }
}

void OpacityMicromapCache::ReleaseEntries()
{
    // The caller drained the GPU (the cache's own submissions run on the same queue).
    m_entries.clear();
    m_retired.clear();
    ReleaseGarbage();
    m_listInFlight = false;
    m_budgetWarned = false;
    m_changedMeshes.clear();
    m_changedMaterials.clear();
    ++m_revision;
    ++m_fullRevision;
}

void OpacityMicromapCache::ReleaseGarbage()
{
    for(auto& blas : m_garbageBottomLevels)
    {
        blas->Shutdown();
    }

    m_garbageBottomLevels.clear();
    m_garbageArrays.clear();
    m_garbageJobs.clear();
    ReleaseOnWorker(std::move(m_garbage));
    m_garbage.clear();
}

void OpacityMicromapCache::ReleaseOnWorker(std::vector<ComPtr<ID3D12Resource>> resources)
{
    if(resources.empty() || !WorkersEnabled())
    {
        return;
    }

    std::erase_if(m_writes, [](const JobPool::Handle& write) { return write.Finished(); });
    m_writes.push_back(JobPool::Pool::Shared().Submit(JobPool::Priority::Background, 0,
        [resources = std::move(resources)](const JobPool::Context&) mutable { resources.clear(); }));
}

std::uint64_t OpacityMicromapCache::UsedBytes() const
{
    std::uint64_t bytes = 0;

    for(const auto& [key, entry] : m_entries)
    {
        if(entry->step == Entry::Step::Ready || entry->step == Entry::Step::Loaded || entry->step == Entry::Step::BuildPending ||
            entry->step == Entry::Step::Built || entry->step == Entry::Step::CompactPending)
        {
            bytes += entry->data.size();
        }
    }

    return bytes;
}

void OpacityMicromapCache::Fail(Entry& entry, const std::string& reason)
{
    entry.step = Entry::Step::Failed;
    // A list being recorded (or in flight) may still reference these: kept until the cache's next list completion.
    for(auto& job : entry.jobs)
    {
        m_garbageJobs.push_back(std::move(job));
    }

    for(auto& resource : entry.buildResources)
    {
        m_garbage.push_back(std::move(resource));
    }

    if(entry.keyReadback)
    {
        m_garbage.push_back(std::move(entry.keyReadback));
    }

    if(entry.blas)
    {
        m_garbageBottomLevels.push_back(std::move(entry.blas));
    }

    if(entry.array)
    {
        m_garbageArrays.push_back(std::move(entry.array));
    }

    if(entry.compacted)
    {
        m_garbageArrays.push_back(std::move(entry.compacted));
    }

    entry.compactedSizeReadback.Reset();
    entry.jobs.clear();
    entry.buildResources.clear();
    ++m_revision;
    // P-17: only this mesh's answers changed (the scene revisits only its instances).
    m_changedMeshes.push_back(entry.mesh);
    Log::Warning("Opacity micromaps: a mesh keeps the exact alpha test (" + reason + ").");
}

void OpacityMicromapCache::Advance(std::uint64_t lastSubmittedFrameFence, std::uint64_t completedFrameFence)
{
    if(!m_enabled)
    {
        return;
    }

    // Retired entries: destroyed once every frame submission made while they could be referenced completed (and the cache's
    // own work on them finished).
    const std::uint64_t ownCompleted = m_fence->GetCompletedValue();

    for(auto it = m_retired.begin(); it != m_retired.end();)
    {
        Entry& entry = **it;

        if(entry.retirePhase == 0)
        {
            entry.retireFence = lastSubmittedFrameFence + 1;
            entry.retirePhase = 1;
        }

        if(entry.retirePhase == 1 && lastSubmittedFrameFence >= entry.retireFence)
        {
            entry.retirePhase = 2;
        }

        if(entry.retirePhase == 2 && completedFrameFence >= entry.retireFence && ownCompleted >= entry.pendingFence)
        {
            it = m_retired.erase(it);
        }
        else
        {
            ++it;
        }
    }

    // H1: keys whose digest and cache file finished on their worker.
    for(auto& [key, entry] : m_entries)
    {
        if(entry->step == Entry::Step::KeyHashing && entry->keyHash.valid() &&
            entry->keyHash.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            FinishKey(*entry);
        }
    }

    // The previous list completed: finish its steps.
    if(m_listInFlight && ownCompleted >= m_fenceValue)
    {
        m_listInFlight = false;
        ReleaseGarbage();

        for(auto& [key, entry] : m_entries)
        {
            switch(entry->step)
            {
            case Entry::Step::KeyPending:
                CompleteKey(*entry);
                break;
            case Entry::Step::BakePending:
                CompleteBakes(*entry);
                break;
            case Entry::Step::BuildPending:
                CompleteBuild(*entry);
                break;
            case Entry::Step::CompactPending:
                CompleteCompaction(*entry);
                break;
            default:
                break;
            }
        }
    }

    if(m_listInFlight)
    {
        return;
    }

    if(m_fence->GetCompletedValue() >= m_fenceValue)
    {
        ReleaseGarbage();
    }

    // The next list: keys, bakes and builds, bounded per list.
    std::size_t keys = 0;
    std::size_t bakes = 0;
    std::size_t builds = 0;
    std::size_t buildTriangles = 0;
    bool recording = false;
    const auto started = std::chrono::steady_clock::now();
    const auto hasTime = [&]
    {
        return !recording || !WorkersEnabled() ||
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count() < RecordMilliseconds;
    };

    auto begin = [&]()
    {
        if(!recording)
        {
            m_allocator->Reset();
            m_list->Reset(m_allocator.Get(), nullptr);
            m_baker.BeginList(m_list.Get());
            recording = true;
        }
    };

    // Bake-only entries wait for all the others.
    const bool busy = std::any_of(m_entries.begin(), m_entries.end(), [](const auto& item)
    {
        const Entry& entry = *item.second;
        return !entry.bakeOnly && entry.step != Entry::Step::Ready && entry.step != Entry::Step::Failed;
    });
    // P-17: key buffers held by waiting bake-only entries do not count, or bake-only entries that got theirs while nothing
    // else was queued would keep the entries they wait for from ever getting one (every entry stalled).
    std::size_t keyBuffers = static_cast<std::size_t>(std::ranges::count_if(m_entries, [&](const auto& item)
    {
        return item.second->step == Entry::Step::Queued && item.second->keyBuffer != nullptr &&
            !(item.second->bakeOnly && busy);
    }));

    for(auto& [key, entry] : m_entries)
    {
        // Only entries the latest opacity pass asked for (their mesh is in the active membership).
        if(entry->lastAcquired != m_acquirePass || (entry->bakeOnly && busy))
        {
            continue;
        }

        if(entry->step == Entry::Step::Queued && WorkersEnabled() && !entry->keyBuffer)
        {
            // A few at a time: a readback holds whole textures.
            if(keyBuffers < KeysPerList)
            {
                PrepareKey(*entry);
                ++keyBuffers;
            }
        }
        else if(entry->step == Entry::Step::Queued && keys < KeysPerList && hasTime() &&
            (!entry->keyBuffer || entry->keyBufferJob.Finished()))
        {
            begin();
            RecordKey(*entry, m_list.Get());
            ++keys;
        }
        else if(entry->step == Entry::Step::Keyed && bakes < BakesPerList && hasTime())
        {
            // Without a textured submesh there is nothing to bake.
            if(!m_baker.IsAvailable() && std::any_of(entry->submeshes.begin(), entry->submeshes.end(),
                    [](const Entry::Submesh& submesh) { return submesh.kind == Entry::Kind::Textured; }))
            {
                Fail(*entry, "not in the micromap cache and no baker");
                continue;
            }

            begin();

            if(RecordBakes(*entry, m_list.Get()))
            {
                ++bakes;
            }
        }
        else if(entry->step == Entry::Step::Loaded && entry->bakeOnly)
        {
            entry->step = Entry::Step::Ready;
            entry->descs = {};
            entry->indices = {};
            entry->data = {};
            entry->vertexBuffer.Reset();
            entry->indexBuffer.Reset();
            entry->geometryLease = {};
            entry->textures.clear();
        }
        else if(entry->step == Entry::Step::Loaded && !entry->buildInputsStarted)
        {
            StartBuildInputs(*entry);
        }
        else if(entry->step == Entry::Step::Loaded && builds < BuildsPerList && buildTriangles < BuildTrianglesPerList &&
            entry->buildInputsJob.Finished() && hasTime())
        {
            begin();

            if(RecordBuild(*entry, m_list.Get()))
            {
                ++builds;
                buildTriangles += entry->indices.size();
            }
        }
        else if(entry->step == Entry::Step::Built && builds < BuildsPerList && hasTime())
        {
            begin();
            RecordCompaction(*entry, m_list.Get());
            ++builds;
        }
    }

    if(!recording)
    {
        return;
    }

    if(FAILED(m_list->Close()))
    {
        Log::Error("Opacity micromaps: the cache's command list failed to close; micromaps are off.");
        m_enabled = false;
        ++m_revision;
        ++m_fullRevision;
        return;
    }

    ID3D12CommandList* lists[] = {m_list.Get()};
    m_queue->ExecuteCommandLists(1, lists);
    ++m_fenceValue;
    m_queue->Signal(m_fence.Get(), m_fenceValue);
    m_listInFlight = true;

    for(auto& [key, entry] : m_entries)
    {
        if(entry->step == Entry::Step::KeyPending || entry->step == Entry::Step::BakePending ||
            entry->step == Entry::Step::BuildPending || entry->step == Entry::Step::CompactPending)
        {
            entry->pendingFence = (std::max)(entry->pendingFence, m_fenceValue);
        }
    }
}

std::uint64_t OpacityMicromapCache::LayOutKey(Entry& entry)
{
    // Readback layout: vertex buffer range, index buffer range, each texture's mip 0 (placed footprints, 512-aligned).
    entry.keyVertexBytes = static_cast<std::uint64_t>(entry.vertexCount) * entry.vertexStride;
    entry.keyIndexBytes = static_cast<std::uint64_t>(entry.indexCount) * 4;
    std::uint64_t bytes = entry.keyVertexBytes + entry.keyIndexBytes;
    entry.keyTextureOffsets.clear();

    for(Entry::TextureInput& texture : entry.textures)
    {
        const D3D12_RESOURCE_DESC description = texture.resource->GetDesc();
        UINT64 total = 0;
        bytes = (bytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~std::uint64_t{D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1};
        m_device->GetCopyableFootprints(&description, 0, 1, bytes, &texture.footprint, &texture.rows, &texture.rowBytes,
            &total);
        entry.keyTextureOffsets.push_back(bytes);
        bytes += total;
    }

    return bytes;
}

void OpacityMicromapCache::PrepareKey(Entry& entry)
{
    const std::uint64_t bytes = LayOutKey(entry);
    entry.keyBuffer = std::make_shared<Entry::KeyBuffer>();
    entry.keyBufferJob = JobPool::Pool::Shared().Submit(JobPool::Priority::Load, 0,
        [buffer = entry.keyBuffer, device = m_device, bytes](const JobPool::Context&)
        {
            buffer->resource = CreateBuffer(device.Get(), bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        });
}

void OpacityMicromapCache::RecordKey(Entry& entry, ID3D12GraphicsCommandList4* list)
{
    if(entry.keyBuffer)
    {
        entry.keyReadback = std::move(entry.keyBuffer->resource);
        entry.keyBuffer.reset();
    }
    else
    {
        entry.keyReadback = CreateBuffer(m_device.Get(), LayOutKey(entry), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    }

    if(!entry.keyReadback)
    {
        Fail(entry, "key readback allocation failed");
        return;
    }

    std::vector<D3D12_RESOURCE_BARRIER> to;
    std::vector<D3D12_RESOURCE_BARRIER> back;
    to.push_back(Transition(entry.vertexBuffer.Get(), entry.vertexState, D3D12_RESOURCE_STATE_COPY_SOURCE));
    back.push_back(Transition(entry.vertexBuffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, entry.vertexState));

    if(entry.indexBuffer != entry.vertexBuffer)
    {
        to.push_back(Transition(entry.indexBuffer.Get(), entry.indexState, D3D12_RESOURCE_STATE_COPY_SOURCE));
        back.push_back(Transition(entry.indexBuffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, entry.indexState));
    }

    for(const Entry::TextureInput& texture : entry.textures)
    {
        to.push_back(Transition(texture.resource, texture.state, D3D12_RESOURCE_STATE_COPY_SOURCE, 0));
        back.push_back(Transition(texture.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, texture.state, 0));
    }

    list->ResourceBarrier(static_cast<UINT>(to.size()), to.data());
    list->CopyBufferRegion(entry.keyReadback.Get(), 0, entry.vertexBuffer.Get(), entry.vertexOffset, entry.keyVertexBytes);
    list->CopyBufferRegion(entry.keyReadback.Get(), entry.keyVertexBytes, entry.indexBuffer.Get(), entry.indexOffset,
        entry.keyIndexBytes);

    for(const Entry::TextureInput& texture : entry.textures)
    {
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = entry.keyReadback.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = texture.footprint;
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = texture.resource;
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        source.SubresourceIndex = 0;
        list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    }

    list->ResourceBarrier(static_cast<UINT>(back.size()), back.data());
    entry.step = Entry::Step::KeyPending;
}

void OpacityMicromapCache::CompleteKey(Entry& entry)
{
    void* mapped = nullptr;

    if(!entry.keyReadback || FAILED(entry.keyReadback->Map(0, nullptr, &mapped)))
    {
        Fail(entry, "key readback unavailable");
        return;
    }

    const auto* bytes = static_cast<const std::uint8_t*>(mapped);
    std::vector<KeySubmesh> submeshes;
    std::vector<KeyTexture> textures;

    for(const Entry::Submesh& submesh : entry.submeshes)
    {
        submeshes.push_back({submesh.firstIndex, submesh.indexCount, {submesh.kind, submesh.uniformIndex, submesh.sdkCutoff},
            static_cast<std::uint32_t>(submesh.texture)});
    }

    for(std::size_t index = 0; index < entry.textures.size(); ++index)
    {
        const Entry::TextureInput& texture = entry.textures[index];
        const D3D12_RESOURCE_DESC description = texture.resource->GetDesc();
        textures.push_back({static_cast<std::uint32_t>(description.Format), description.Width, description.Height,
            description.MipLevels, bytes + entry.keyTextureOffsets[index], texture.footprint.Footprint.RowPitch, texture.rowBytes,
            texture.rows});
    }

    KeyInputs inputs;
    inputs.vertexCount = entry.vertexCount;
    inputs.indexCount = entry.indexCount;
    inputs.uvs = bytes + entry.uvOffset;
    inputs.uvStride = entry.vertexStride;
    inputs.indices = bytes + entry.keyVertexBytes;

    // H1 (load hitches): the digest (125-226 ms over large textures) and the cache file's read run on a worker; the readback
    // stays mapped until FinishKey. The task owns the submesh and texture lists the inputs point into.
    const std::uint32_t level = entry.initialLevel;
    std::filesystem::path cacheDirectory = m_cacheDirectory;
    entry.keyHash = std::async(std::launch::async, [inputs, submeshes = std::move(submeshes), textures = std::move(textures), level,
        cacheDirectory = std::move(cacheDirectory)]() mutable
    {
        KeyHash result;
        inputs.submeshes = submeshes;
        inputs.textures = textures;
        result.digested = DigestInputs(inputs, result.inputDigest, &result.summary);

        if(!result.digested)
        {
            return result;
        }

        result.key = KeyAtLevel(result.inputDigest, level);

        if(cacheDirectory.empty())
        {
            return result;
        }

        // As LoadFromDisk's read of the project's disk cache.
        result.diskConsulted = true;
        std::ifstream stream(cacheDirectory / (Hex(result.key) + ".omm"), std::ios::binary | std::ios::ate);

        if(!stream)
        {
            return result;
        }

        const std::streamoff size = stream.tellg();

        if(size <= 0 || size > (std::streamoff{1} << 31))
        {
            return result;
        }

        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        stream.seekg(0);
        Blob blob;

        if(stream.read(reinterpret_cast<char*>(bytes.data()), size) && ParseBlob(bytes, blob))
        {
            result.diskBlob = std::move(blob);
        }

        return result;
    });
    entry.step = Entry::Step::KeyHashing;
}

void OpacityMicromapCache::FinishKey(Entry& entry)
{
    KeyHash result = entry.keyHash.get();
    const D3D12_RANGE written{0, 0};
    entry.keyReadback->Unmap(0, &written);
    ReleaseOnWorker({entry.keyReadback});
    entry.keyReadback.Reset();
    entry.inputs = std::move(result.summary);

    if(!result.digested)
    {
        Fail(entry, "SHA-256 unavailable");
        return;
    }

    entry.inputDigest = result.inputDigest;
    entry.level = entry.initialLevel;
    ComputeKey(entry);
    entry.step = Entry::Step::Keyed;

    if(LoadFromDisk(entry, result.diskConsulted && entry.key == result.key ? &result.diskBlob : nullptr))
    {
        ++m_totals.diskHits;
        entry.step = Entry::Step::Loaded;
    }
    else if(!m_baker.IsAvailable())
    {
        Log::Info("Opacity micromaps: no cached micromaps for key " + Hex(entry.key).substr(0, 16) + " (" + entry.inputs + ").");
    }
}

void OpacityMicromapCache::ComputeKey(Entry& entry)
{
    entry.key = KeyAtLevel(entry.inputDigest, entry.level);
}

OpacityMicromapCache::SubmeshRule OpacityMicromapCache::MaskedSubmeshRule(float opacityCutoff, float geometryOpacity,
    bool hasTexture)
{
    if(opacityCutoff <= 0.0f)
    {
        return {SubmeshKind::Uniform, -2, 0.0f};
    }

    if(geometryOpacity <= 0.0f)
    {
        return {SubmeshKind::Uniform, -1, 0.0f};
    }

    if(!hasTexture)
    {
        return {SubmeshKind::Uniform, geometryOpacity >= opacityCutoff ? -2 : -1, 0.0f};
    }

    return {SubmeshKind::Textured, -2, SdkCutoff(opacityCutoff, geometryOpacity)};
}

bool OpacityMicromapCache::DigestInputs(const KeyInputs& inputs, Digest& digest, std::string* summary)
{
    Hasher hasher;
    hasher.Add(KeyVersion.data(), KeyVersion.size());
    hasher.AddValue(inputs.vertexCount);
    hasher.AddValue(inputs.indexCount);

    // Per-input digests for the log (which input differs when a cooked game misses a shipped blob).
    Hasher uvHasher;
    Hasher indexHasher;

    // Only the texture coordinates of the vertices (positions and normals do not change micromaps).
    for(std::uint32_t vertex = 0; vertex < inputs.vertexCount; ++vertex)
    {
        const std::uint8_t* uv = inputs.uvs + static_cast<std::uint64_t>(vertex) * inputs.uvStride;
        hasher.Add(uv, 8);
        uvHasher.Add(uv, 8);
    }

    const std::size_t indexBytes = static_cast<std::size_t>(inputs.indexCount) * 4;
    hasher.Add(inputs.indices, indexBytes);
    indexHasher.Add(inputs.indices, indexBytes);
    Digest part{};
    std::string text = std::format("{} vertices, {} indices", inputs.vertexCount, inputs.indexCount);
    text += ", uv " + (uvHasher.Finish(part) ? Hex(part).substr(0, 12) : std::string("?"));
    text += ", indices " + (indexHasher.Finish(part) ? Hex(part).substr(0, 12) : std::string("?"));

    for(const KeySubmesh& submesh : inputs.submeshes)
    {
        const bool textured = submesh.rule.kind == SubmeshKind::Textured;
        hasher.AddValue(submesh.firstIndex);
        hasher.AddValue(submesh.indexCount);
        hasher.AddValue(static_cast<std::uint32_t>(submesh.rule.kind));
        hasher.AddValue(submesh.rule.uniformIndex);
        hasher.AddValue(textured ? submesh.texture : std::uint32_t{0});
        hasher.AddValue(FloatBits(textured ? submesh.rule.sdkCutoff : 0.0f));
        text += std::format(", submesh {}+{} kind {} cutoff {:a}", submesh.firstIndex, submesh.indexCount,
            static_cast<int>(submesh.rule.kind), textured ? submesh.rule.sdkCutoff : 0.0f);
    }

    for(const KeyTexture& texture : inputs.textures)
    {
        hasher.AddValue(texture.format);
        hasher.AddValue(texture.width);
        hasher.AddValue(texture.height);
        Hasher textureHasher;

        for(std::uint32_t row = 0; row < texture.rowCount; ++row)
        {
            const std::uint8_t* first = texture.rows + static_cast<std::uint64_t>(row) * texture.rowPitch;
            hasher.Add(first, static_cast<std::size_t>(texture.rowBytes));
            textureHasher.Add(first, static_cast<std::size_t>(texture.rowBytes));
        }

        text += std::format(", texture {}x{} format {} mips {} {}", texture.width, texture.height, texture.format,
            texture.mipLevels, textureHasher.Finish(part) ? Hex(part).substr(0, 12) : std::string("?"));
    }

    if(summary)
    {
        *summary = std::move(text);
    }

    return hasher.Finish(digest);
}

OpacityMicromapCache::Digest OpacityMicromapCache::KeyAtLevel(const Digest& inputDigest, std::uint32_t level)
{
    Hasher hasher;
    hasher.Add(inputDigest.data(), inputDigest.size());
    hasher.AddValue(level);
    hasher.AddValue(FloatBits(DynamicSubdivisionScale));
    hasher.AddValue(static_cast<std::uint32_t>(SceneBudgetBytes >> 20));
    Digest key{};
    hasher.Finish(key);
    return key;
}

std::string OpacityMicromapCache::FileName(const Digest& key)
{
    return Hex(key) + ".omm";
}

std::vector<std::string> OpacityMicromapCache::CandidateFileNames(const KeyInputs& inputs)
{
    Digest inputDigest{};

    if(!DigestInputs(inputs, inputDigest))
    {
        return {};
    }

    // The levels CompleteBakes steps through when an entry does not fit the scene budget.
    std::vector<std::string> names;

    for(std::uint32_t level = MaximumSubdivisionLevel; ; level -= 2)
    {
        names.push_back(FileName(KeyAtLevel(inputDigest, level)));

        if(level < 3)
        {
            break;
        }
    }

    return names;
}

bool OpacityMicromapCache::RecordBakes(Entry& entry, ID3D12GraphicsCommandList4* list)
{
    entry.jobs.clear();
    entry.jobSubmeshes.clear();

    for(std::size_t index = 0; index < entry.submeshes.size(); ++index)
    {
        const Entry::Submesh& submesh = entry.submeshes[index];

        if(submesh.kind != Entry::Kind::Textured)
        {
            continue;
        }

        OpacityMicromapBaker::Input input;
        input.vertexBuffer = entry.vertexBuffer.Get();
        input.vertexStride = entry.vertexStride;
        input.texCoordOffset = static_cast<std::uint32_t>(entry.vertexOffset + entry.uvOffset);
        input.indexBuffer = entry.indexBuffer.Get();
        input.indexOffset = static_cast<std::uint32_t>(entry.indexOffset / 4) + submesh.firstIndex;
        input.indexCount = submesh.indexCount;
        input.alphaTexture = entry.textures[submesh.texture].resource;
        input.alphaCutoff = submesh.sdkCutoff;
        input.maxSubdivisionLevel = entry.level;
        input.dynamicSubdivisionScale = DynamicSubdivisionScale;
        input.maxArrayBytes = static_cast<std::uint32_t>(SceneBudgetBytes);
        std::string error;
        auto job = m_baker.Record(list, input, error);

        if(!job)
        {
            // A full descriptor heap only defers the bake to a later list.
            if(error.find("heap full") != std::string::npos && !entry.jobs.empty())
            {
                for(auto& recorded : entry.jobs)
                {
                    m_garbageJobs.push_back(std::move(recorded));
                }

                entry.jobs.clear();
                entry.jobSubmeshes.clear();
                return false;
            }

            Fail(entry, "bake: " + error);
            return false;
        }

        entry.jobs.push_back(std::move(job));
        entry.jobSubmeshes.push_back(index);
    }

    entry.step = Entry::Step::BakePending;
    ++m_totals.bakes;
    return true;
}

void OpacityMicromapCache::CompleteBakes(Entry& entry)
{
    const std::uint32_t triangles = entry.indexCount / 3;
    entry.descs.clear();
    entry.data.clear();
    entry.indices.assign(triangles, -2);
    entry.unknownMicroTriangles = 0;
    entry.knownMicroTriangles = 0;

    for(const Entry::Submesh& submesh : entry.submeshes)
    {
        if(submesh.kind == Entry::Kind::Uniform)
        {
            std::fill_n(entry.indices.begin() + submesh.firstIndex / 3, submesh.indexCount / 3, submesh.uniformIndex);
        }
    }

    for(std::size_t job = 0; job < entry.jobs.size(); ++job)
    {
        OpacityMicromapBaker::Result result;
        std::string error;

        if(!OpacityMicromapBaker::Read(*entry.jobs[job], result, error))
        {
            Fail(entry, "bake readback: " + error);
            return;
        }

        const Entry::Submesh& submesh = entry.submeshes[entry.jobSubmeshes[job]];

        if(result.indices.size() != submesh.indexCount / 3)
        {
            Fail(entry, "bake produced another triangle count");
            return;
        }

        // Each bake's data starts 256-aligned in the merged array; its descs and indices are re-based.
        const std::size_t dataBase = (entry.data.size() + 255) & ~std::size_t{255};
        const auto descBase = static_cast<std::int32_t>(entry.descs.size());
        entry.data.resize(dataBase);
        entry.data.insert(entry.data.end(), result.arrayData.begin(), result.arrayData.end());

        for(OpacityMicromapBaker::MicromapDesc desc : result.descs)
        {
            desc.byteOffset += static_cast<std::uint32_t>(dataBase);
            entry.descs.push_back(desc);
        }

        for(std::size_t triangle = 0; triangle < result.indices.size(); ++triangle)
        {
            const std::int32_t index = result.indices[triangle];
            entry.indices[submesh.firstIndex / 3 + triangle] = index >= 0 ? index + descBase : index;
        }

        entry.unknownMicroTriangles += result.unknownMicroTriangles;
        entry.knownMicroTriangles += result.opaqueMicroTriangles + result.transparentMicroTriangles;
    }

    entry.jobs.clear();
    entry.jobSubmeshes.clear();

    // Over the scene budget: bake again two levels lower, down to level 1.
    if(!entry.bakeOnly && UsedBytes() + entry.data.size() > SceneBudgetBytes)
    {
        if(entry.level >= 3)
        {
            entry.level -= 2;
            ComputeKey(entry);
            entry.step = Entry::Step::Keyed;

            if(LoadFromDisk(entry))
            {
                ++m_totals.diskHits;
                entry.step = Entry::Step::Loaded;
            }

            return;
        }

        Fail(entry, "over the 64 MiB scene micromap budget");
        return;
    }

    StoreToDisk(entry);
    entry.step = Entry::Step::Loaded;
}

bool OpacityMicromapCache::ParseBlob(std::span<const std::uint8_t> bytes, Blob& blob)
{
    // Header: magic, version, key, triangles, descs, data bytes, unknown and known micro-triangles; payload; SHA-256.
    constexpr std::size_t Header = 4 + 4 + 32 + 4 * 3 + 8 * 2;

    if(bytes.size() < Header + 32 || bytes.size() > (std::size_t{1} << 31))
    {
        return false;
    }

    const std::uint8_t* cursor = bytes.data();
    std::uint32_t version = 0;
    std::uint32_t triangles = 0;
    std::uint32_t descs = 0;
    std::uint32_t dataBytes = 0;
    std::memcpy(&version, cursor + 4, 4);
    std::memcpy(blob.key.data(), cursor + 8, blob.key.size());
    std::memcpy(&triangles, cursor + 40, 4);
    std::memcpy(&descs, cursor + 44, 4);
    std::memcpy(&dataBytes, cursor + 48, 4);
    std::memcpy(&blob.unknownMicroTriangles, cursor + 52, 8);
    std::memcpy(&blob.knownMicroTriangles, cursor + 60, 8);
    const std::uint64_t payload = static_cast<std::uint64_t>(descs) * sizeof(OpacityMicromapBaker::MicromapDesc) +
        static_cast<std::uint64_t>(triangles) * 4 + dataBytes;

    if(std::memcmp(cursor, FileMagic, 4) != 0 || version != FileVersion || Header + payload + 32 != bytes.size())
    {
        return false;
    }

    Digest digest{};
    Hasher hasher;
    hasher.Add(cursor, static_cast<std::size_t>(Header + payload));

    if(!hasher.Finish(digest) || std::memcmp(digest.data(), cursor + Header + payload, digest.size()) != 0)
    {
        return false;
    }

    cursor += Header;
    blob.descs.resize(descs);
    blob.indices.resize(triangles);
    blob.data.resize(dataBytes);

    if(descs > 0)
    {
        std::memcpy(blob.descs.data(), cursor, descs * sizeof(OpacityMicromapBaker::MicromapDesc));
    }

    cursor += descs * sizeof(OpacityMicromapBaker::MicromapDesc);

    if(triangles > 0)
    {
        std::memcpy(blob.indices.data(), cursor, static_cast<std::size_t>(triangles) * 4);
    }

    cursor += static_cast<std::size_t>(triangles) * 4;

    if(dataBytes > 0)
    {
        std::memcpy(blob.data.data(), cursor, dataBytes);
    }

    for(const std::int32_t index : blob.indices)
    {
        if(index >= static_cast<std::int32_t>(descs) || index < -4)
        {
            return false;
        }
    }

    for(const OpacityMicromapBaker::MicromapDesc& desc : blob.descs)
    {
        // A 4-state micromap of level L holds 4^L micro-triangles at 2 bits each (at least one byte).
        if(desc.subdivisionLevel > 12 || desc.format != FourState)
        {
            return false;
        }

        const std::uint64_t micromapBytes = (std::max<std::uint64_t>)(1, (std::uint64_t{1} << (2 * desc.subdivisionLevel)) / 4);

        if(desc.byteOffset + micromapBytes > dataBytes)
        {
            return false;
        }
    }

    return true;
}

bool OpacityMicromapCache::IsValidBlob(std::span<const std::byte> bytes)
{
    Blob blob;
    return ParseBlob({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()}, blob);
}

void OpacityMicromapCache::AddShippedBlobs(std::vector<std::vector<std::byte>> blobs)
{
    std::size_t accepted = 0;

    for(std::vector<std::byte>& bytes : blobs)
    {
        Blob blob;

        if(!ParseBlob({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()}, blob))
        {
            Log::Warning("Opacity micromaps: a shipped micromap blob is invalid and was skipped.");
            continue;
        }

        const Digest key = blob.key;
        m_shippedBlobs.insert_or_assign(key, std::move(bytes));
        ++accepted;
    }

    Log::Info(std::format("Opacity micromaps: {} shipped micromap blob(s) available.", accepted));
}

bool OpacityMicromapCache::LoadFromDisk(Entry& entry, std::optional<Blob>* diskBlob)
{
    // Shipped blobs (cooked games) first, then the project's disk cache.
    std::vector<std::uint8_t> bytes;
    Blob blob;
    bool parsed = false;

    if(const auto shipped = m_shippedBlobs.find(entry.key); shipped != m_shippedBlobs.end())
    {
        const auto* first = reinterpret_cast<const std::uint8_t*>(shipped->second.data());
        bytes.assign(first, first + shipped->second.size());
    }
    else if(diskBlob)
    {
        // H1: read and parsed by the key's worker.
        if(!*diskBlob)
        {
            return false;
        }

        blob = std::move(**diskBlob);
        diskBlob->reset();
        parsed = true;
    }
    else if(!m_cacheDirectory.empty())
    {
        const std::filesystem::path file = m_cacheDirectory / (Hex(entry.key) + ".omm");
        std::ifstream stream(file, std::ios::binary | std::ios::ate);

        if(!stream)
        {
            return false;
        }

        const std::streamoff size = stream.tellg();

        if(size <= 0 || size > (std::streamoff{1} << 31))
        {
            return false;
        }

        bytes.resize(static_cast<std::size_t>(size));
        stream.seekg(0);

        if(!stream.read(reinterpret_cast<char*>(bytes.data()), size))
        {
            return false;
        }
    }
    else
    {
        return false;
    }

    if((!parsed && !ParseBlob(bytes, blob)) || blob.key != entry.key || blob.indices.size() != entry.indexCount / 3)
    {
        return false;
    }

    if(!entry.bakeOnly && UsedBytes() + blob.data.size() > SceneBudgetBytes)
    {
        return false;
    }

    entry.descs = std::move(blob.descs);
    entry.indices = std::move(blob.indices);
    entry.data = std::move(blob.data);
    entry.unknownMicroTriangles = blob.unknownMicroTriangles;
    entry.knownMicroTriangles = blob.knownMicroTriangles;
    return true;
}

void OpacityMicromapCache::StoreToDisk(const Entry& entry)
{
    if(m_cacheDirectory.empty())
    {
        return;
    }

    std::string bytes(FileMagic, 4);
    auto put = [&](const void* data, std::size_t size) { bytes.append(static_cast<const char*>(data), size); };
    const std::uint32_t triangles = static_cast<std::uint32_t>(entry.indices.size());
    const std::uint32_t descs = static_cast<std::uint32_t>(entry.descs.size());
    const std::uint32_t dataBytes = static_cast<std::uint32_t>(entry.data.size());
    put(&FileVersion, 4);
    put(entry.key.data(), entry.key.size());
    put(&triangles, 4);
    put(&descs, 4);
    put(&dataBytes, 4);
    put(&entry.unknownMicroTriangles, 8);
    put(&entry.knownMicroTriangles, 8);
    put(entry.descs.data(), entry.descs.size() * sizeof(OpacityMicromapBaker::MicromapDesc));
    put(entry.indices.data(), entry.indices.size() * 4);
    put(entry.data.data(), entry.data.size());
    std::erase_if(m_writes, [](const JobPool::Handle& write) { return write.Finished(); });
    const std::uint64_t size = bytes.size();
    m_writes.push_back(JobPool::Pool::Shared().Submit(JobPool::Priority::Background, size,
        [bytes = std::move(bytes), file = m_cacheDirectory / (Hex(entry.key) + ".omm")](const JobPool::Context&) mutable
        {
            Digest digest{};
            Hasher hasher;
            hasher.Add(bytes.data(), bytes.size());

            if(!hasher.Finish(digest))
            {
                return;
            }

            bytes.append(reinterpret_cast<const char*>(digest.data()), digest.size());
            std::error_code error;
            std::filesystem::create_directories(file.parent_path(), error);
            std::string failure;

            if(!AtomicFileWrite::Write(file, bytes, failure))
            {
                Log::Warning("Opacity micromaps: cache entry not written (" + failure + ").");
            }
        }));
}

void OpacityMicromapCache::FinishWrites()
{
    for(const JobPool::Handle& write : m_writes)
    {
        write.Wait();
    }

    m_writes.clear();
}

void OpacityMicromapCache::StartBuildInputs(Entry& entry)
{
    entry.buildInputs = std::make_unique<Entry::BuildInputs>();
    entry.buildInputsStarted = true;
    const std::uint64_t bytes = entry.data.size() * 2 + entry.indices.size() * 4 + entry.descs.size() * 16;
    entry.buildInputsJob = JobPool::Pool::Shared().Submit(JobPool::Priority::Load, bytes,
        [&entry, inputs = entry.buildInputs.get(), device = m_device](const JobPool::Context&)
    {
        std::vector<OpacityMicromapBaker::MicromapDesc> descs = entry.descs;
        std::vector<std::uint8_t> data = entry.data;

        // An array needs at least one micromap: a level-0 placeholder no triangle references.
        if(descs.empty())
        {
            descs.push_back({static_cast<std::uint32_t>(data.size()), 0, FourState});
            data.push_back(0);
        }

        data.resize((std::max<std::size_t>)(data.size(), 4));

        // Usage counts: of the array (every desc) and of the BLAS (the indices that name a desc).
        std::map<std::pair<std::uint16_t, std::uint16_t>, std::uint32_t> arrayUsage;
        std::map<std::pair<std::uint16_t, std::uint16_t>, std::uint32_t> blasUsage;

        for(const auto& desc : descs)
        {
            ++arrayUsage[{desc.subdivisionLevel, desc.format}];
        }

        for(const std::int32_t index : entry.indices)
        {
            if(index >= 0)
            {
                ++blasUsage[{descs[index].subdivisionLevel, descs[index].format}];
            }
        }

        for(const auto& [levelFormat, count] : arrayUsage)
        {
            inputs->arrayUsage.push_back({count, levelFormat.first, levelFormat.second});
        }

        for(const auto& [levelFormat, count] : blasUsage)
        {
            inputs->blasUsage.push_back({count, levelFormat.first, levelFormat.second});
        }

        inputs->data = Upload(device.Get(), data.data(), data.size());
        inputs->descs = Upload(device.Get(), descs.data(), descs.size() * sizeof(descs[0]));
        inputs->indices = Upload(device.Get(), entry.indices.data(), entry.indices.size() * 4);

#if defined(ENGINE_HAS_NVAPI)
        if(WorkersEnabled() && inputs->data && inputs->descs && inputs->indices)
        {
            const auto counts = ArrayUsageCounts(inputs->arrayUsage);
            const auto description = DescribeArray(counts, *inputs->data.Get(), *inputs->descs.Get());
            const auto sizes = ArrayPrebuildInfo(device.Get(), description);
            inputs->arrayBytes = sizes.resultDataMaxSizeInBytes;
            inputs->scratch = CreateBuffer(device.Get(), (std::max<std::uint64_t>)(sizes.scratchDataSizeInBytes, 256),
                D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            inputs->compactedSize = CreateBuffer(device.Get(), 256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            inputs->compactedSizeReadback = CreateBuffer(device.Get(), 256, D3D12_HEAP_TYPE_READBACK,
                D3D12_RESOURCE_STATE_COPY_DEST);
        }
#endif
    });
}

bool OpacityMicromapCache::RecordBuild(Entry& entry, ID3D12GraphicsCommandList4* list)
{
#if defined(ENGINE_HAS_NVAPI)
    const std::unique_ptr<Entry::BuildInputs> prepared = std::move(entry.buildInputs);
    entry.buildInputsStarted = false;

    if(!prepared || !prepared->data || !prepared->descs || !prepared->indices)
    {
        Fail(entry, "upload allocation failed");
        return false;
    }

    const auto& dataBuffer = prepared->data;
    const auto& descBuffer = prepared->descs;
    const auto& indexBuffer = prepared->indices;
    const auto arrayCounts = ArrayUsageCounts(prepared->arrayUsage);
    entry.attachment = {};
    entry.attachment.usage = std::move(prepared->blasUsage);

    const auto inputs = DescribeArray(arrayCounts, *dataBuffer.Get(), *descBuffer.Get());
    NVAPI_D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_PREBUILD_INFO prebuildInfo{};

    if(WorkersEnabled())
    {
        prebuildInfo.resultDataMaxSizeInBytes = prepared->arrayBytes;
    }
    else
    {
        prebuildInfo = ArrayPrebuildInfo(m_device.Get(), inputs);
    }

    if(prebuildInfo.resultDataMaxSizeInBytes == 0)
    {
        Fail(entry, "OMM array prebuild failed");
        return false;
    }

    std::string error;
    entry.array = BLASMemoryPool::Allocate(m_pool, m_device.Get(), prebuildInfo.resultDataMaxSizeInBytes, error);
    auto scratch = WorkersEnabled() ? prepared->scratch :
        CreateBuffer(m_device.Get(), (std::max<std::uint64_t>)(prebuildInfo.scratchDataSizeInBytes, 256),
            D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

    if(!entry.array || !scratch)
    {
        Fail(entry, "OMM array allocation failed" + (error.empty() ? std::string() : ": " + error));
        return false;
    }

    entry.arrayBytes = prebuildInfo.resultDataMaxSizeInBytes;
    NVAPI_D3D12_BUILD_RAYTRACING_OPACITY_MICROMAP_ARRAY_DESC build{};
    build.destOpacityMicromapArrayData = entry.array->GetGPUAddress();
    build.inputs = inputs;
    build.scratchOpacityMicromapArrayData = scratch->GetGPUVirtualAddress();
    NVAPI_BUILD_RAYTRACING_OPACITY_MICROMAP_ARRAY_PARAMS parameters{};
    parameters.version = NVAPI_BUILD_RAYTRACING_OPACITY_MICROMAP_ARRAY_PARAMS_VER;
    parameters.pDesc = &build;

    if(NvAPI_D3D12_BuildRaytracingOpacityMicromapArray(list, &parameters) != NVAPI_OK)
    {
        Fail(entry, "OMM array build failed");
        return false;
    }

    // The BLAS build reads the array.
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = entry.array->GetResource();
    list->ResourceBarrier(1, &barrier);

    entry.attachment.arrayAddress = entry.array->GetGPUAddress();
    entry.attachment.indexBufferAddress = indexBuffer->GetGPUVirtualAddress();

    RayTracingGeometryDescription geometry{};
    geometry.mesh = entry.mesh;
    // Non-opaque geometry: micro-triangles the micromaps call unknown reach the alpha test.
    geometry.opaque = false;
    geometry.opacityMicromaps = &entry.attachment;
    RayTracingBottomLevelDescription description{};
    description.geometries.push_back(geometry);
    description.buildPreference = RayTracingAccelerationStructureBuildPreference::FastTrace;
    description.memoryPool = m_pool;
    description.allowCompaction = true;
    description.boundingRadius = entry.boundingRadius;
    entry.blas = std::make_unique<BottomLevelAccelerationStructure>();

    if(!entry.blas->Initialize(m_device.Get(), list, description))
    {
        entry.blas.reset();
        Fail(entry, "OMM BLAS build failed");
        return false;
    }

    entry.blasBytes = entry.blas->GetResultAllocation() ? entry.blas->GetResultAllocation()->GetSize() : 0;

    // The compacted size, written after the build (Initialize ended with the result's UAV barrier) and read back.
    auto compactedSize = WorkersEnabled() ? prepared->compactedSize :
        CreateBuffer(m_device.Get(), 256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    entry.compactedSizeReadback = WorkersEnabled() ? prepared->compactedSizeReadback :
        CreateBuffer(m_device.Get(), 256, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

    if(compactedSize && entry.compactedSizeReadback)
    {
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC info{};
        info.DestBuffer = compactedSize->GetGPUVirtualAddress();
        info.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
        const D3D12_GPU_VIRTUAL_ADDRESS source = entry.blas->GetGPUAddress();
        list->EmitRaytracingAccelerationStructurePostbuildInfo(&info, 1, &source);

        // The emit promoted the buffer to UNORDERED_ACCESS.
        D3D12_RESOURCE_BARRIER toCopy{};
        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toCopy.Transition.pResource = compactedSize.Get();
        toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &toCopy);
        list->CopyBufferRegion(entry.compactedSizeReadback.Get(), 0, compactedSize.Get(), 0,
            sizeof(D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE_DESC));
    }
    else
    {
        entry.compactedSizeReadback.Reset();
    }

    entry.buildResources = {dataBuffer, descBuffer, indexBuffer, scratch};
    entry.micromapIndices = indexBuffer;

    if(compactedSize)
    {
        entry.buildResources.push_back(compactedSize);
    }
    entry.step = Entry::Step::BuildPending;
    return true;
#else
    Fail(entry, "NVAPI not compiled in");
    return false;
#endif
}

void OpacityMicromapCache::CompleteBuild(Entry& entry)
{
    ReleaseOnWorker(std::move(entry.buildResources));
    entry.buildResources.clear();
    entry.compactedBytes = 0;

    if(entry.compactedSizeReadback)
    {
        const D3D12_RANGE range{0, sizeof(std::uint64_t)};
        void* mapped = nullptr;

        if(SUCCEEDED(entry.compactedSizeReadback->Map(0, &range, &mapped)))
        {
            std::memcpy(&entry.compactedBytes, mapped, sizeof(std::uint64_t));
            const D3D12_RANGE written{0, 0};
            entry.compactedSizeReadback->Unmap(0, &written);
        }

        ReleaseOnWorker({entry.compactedSizeReadback});
        entry.compactedSizeReadback.Reset();
    }

    // Compacted when that saves memory (the frame queue never saw the uncompacted result: the entry is not ready yet).
    if(entry.compactedBytes > 0 && entry.compactedBytes < entry.blasBytes)
    {
        entry.step = Entry::Step::Built;
        return;
    }

    MarkReady(entry);
}

void OpacityMicromapCache::RecordCompaction(Entry& entry, ID3D12GraphicsCommandList4* list)
{
    entry.compacted = BottomLevelAccelerationStructure::RecordCompactedCopy(m_device.Get(), list, m_pool,
        entry.blas->GetGPUAddress(), entry.compactedBytes);

    if(entry.compacted)
    {
        entry.step = Entry::Step::CompactPending;
    }
    else
    {
        // The copy's allocation failed (logged): the uncompacted result serves.
        MarkReady(entry);
    }
}

void OpacityMicromapCache::CompleteCompaction(Entry& entry)
{
    // The uncompacted result is released here: only the cache's own (completed) lists referenced it.
    entry.blas->AdoptCompactedResult(std::move(entry.compacted));
    entry.blasBytes = entry.blas->GetResultAllocation() ? entry.blas->GetResultAllocation()->GetSize() : 0;
    MarkReady(entry);
}

void OpacityMicromapCache::MarkReady(Entry& entry)
{
    entry.step = Entry::Step::Ready;
    ++m_revision;
    // P-17: only this mesh's answers changed (the scene revisits only its instances).
    m_changedMeshes.push_back(entry.mesh);

    const std::uint64_t used = UsedBytes();

    if(used > SceneWarningBytes && !m_budgetWarned)
    {
        m_budgetWarned = true;
        Log::Warning(std::format("Opacity micromaps: {:.1f} MiB of micromap data in the scene (warning above 32 MiB, "
            "budget 64 MiB).", static_cast<double>(used) / (1024.0 * 1024.0)));
    }

    const double total = static_cast<double>(entry.unknownMicroTriangles + entry.knownMicroTriangles);
    Log::Info(std::format("Opacity micromaps: mesh ready ({} triangles, {} micromaps, level cap {}, {:.1f} KiB data, "
        "{:.1f} KiB array, {:.1f} KiB BLAS, unknown {:.1f}%, key {}).", entry.indices.size(), entry.descs.size(), entry.level,
        entry.data.size() / 1024.0, entry.arrayBytes / 1024.0, entry.blasBytes / 1024.0,
        total > 0.0 ? 100.0 * static_cast<double>(entry.unknownMicroTriangles) / total : 0.0, Hex(entry.key).substr(0, 16)));
    Log::Info("Opacity micromaps: key " + Hex(entry.key).substr(0, 16) + " inputs: " + entry.inputs + ".");
}

OpacityMicromapCache::Statistics OpacityMicromapCache::GetStatistics() const
{
    Statistics statistics = m_totals;

    for(const auto& [key, entry] : m_entries)
    {
        ++statistics.entries;

        if(entry->step == Entry::Step::Ready)
        {
            ++statistics.ready;
            statistics.dataBytes += entry->data.size();
            statistics.arrayBytes += entry->arrayBytes;
            statistics.blasBytes += entry->blasBytes;
        }
        else if(entry->step == Entry::Step::Failed)
        {
            ++statistics.failed;
        }
    }

    return statistics;
}
