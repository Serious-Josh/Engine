#include "Renderer/Wind/WindPass.h"

#include "Core/Log.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Mesh.h"
#include "Renderer/MeshArena.h"
#include "Renderer/RayTracing/RayClusters.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/UploadBuffer.h"
#include "Renderer/Vertex.h"
#include "Renderer/Wind/WindSway.h"
#include "Debug/MemoryReleaseLog.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include <wrl/client.h>

namespace
{
    // Must match WindDeform.hlsl's WindDeformConstants.
    struct WindDeformConstants
    {
        std::uint32_t sourceVertices = UINT32_MAX;
        std::uint32_t windStream = UINT32_MAX;
        std::uint32_t sourceMorph = UINT32_MAX;
        std::uint32_t vertexCount = 0;
        std::uint32_t targetVertices = UINT32_MAX;
        std::uint32_t targetPrevious = UINT32_MAX;
        std::uint32_t targetMorph = UINT32_MAX;
        std::uint32_t profile = 0;
        float time = 0.0f;
        float strength = 0.0f;
        float reach = 0.0f;
        std::uint32_t first = 1;
        float frameBase[3] = {0.0f, 0.0f, 0.0f};
        float frameHeight = 0.0f;
        float direction[3] = {1.0f, 0.0f, 0.0f};
        float phase = 0.0f;
        float side[3] = {0.0f, 1.0f, 0.0f};
        std::uint32_t widening = UINT32_MAX;
        // Foliage: the mesh's bend, branch and flutter strengths (MeshWindParameters).
        float bend = 1.0f;
        float branches = 1.0f;
        float flutter = 1.0f;
        // Foliage: the plant's motion (WindPlantMotion): trunk frequency (Hz), trunk rigidity, branch frequency (Hz) and the
        // branches' amplitude (a share of the plant's height per unit of strength).
        float trunkHertz = 0.35f;
        float rigidity = 1.0f;
        float branchHertz = 1.3f;
        float branchAmplitude = 0.15f;
        float padding = 0.0f;
    };

    static_assert(sizeof(WindDeformConstants) == 128);

    // Must match WindClusterGather.hlsl's WindClusterGatherConstants.
    struct WindClusterGatherConstants
    {
        std::uint32_t poseVertices = UINT32_MAX;
        std::uint32_t clusterVertices = UINT32_MAX;
        std::uint32_t clusterPositions = UINT32_MAX;
        std::uint32_t clusterVertexCount = 0;
    };

    // The band strengths (wind speed over 10 m/s, over stiffness); an instance takes the nearest. Below the first band's
    // half, the wind is too calm to bend anything visibly.
    constexpr float BandStrengths[WindPass::BandCount] = {0.2f, 0.5f, 0.9f, 1.4f};
    // New poses per frame, and their vertices.
    constexpr std::uint32_t PosesPerFrame = 16;
    // A pose nobody asked for in this many frames goes; its memory after the frames that may still draw it.
    constexpr std::uint64_t UnusedPoseFrames = 300;
    constexpr std::uint64_t RetiredFrames = 8;
    // The variant number of a promoted plant's own pose.
    constexpr std::uint32_t OwnVariant = 0xFFFFFFFFu;

    std::uint64_t PoseBudgetBytes()
    {
        static const std::uint64_t bytes = []
        {
            const char* value = std::getenv("ENGINE_WIND_POSE_MIB");
            const long megabytes = value && *value ? std::atol(value) : 256;
            return static_cast<std::uint64_t>((std::max)(megabytes, 0L)) << 20;
        }();
        return bytes;
    }

    std::uint32_t Hash(std::uint64_t value)
    {
        value ^= value >> 33;
        value *= 0xFF51AFD7ED558CCDull;
        value ^= value >> 33;
        value *= 0xC4CEB9FE1A85EC53ull;
        value ^= value >> 33;
        return static_cast<std::uint32_t>(value);
    }

    // Thread Set cells: the most triangles whose spans move a frame (the rest stand still).
    std::uint64_t ThreadTriangleBudget()
    {
        static const std::uint64_t triangles = []
        {
            const char* value = std::getenv("ENGINE_WIND_THREAD_TRIANGLES");
            const long long count = value && *value ? std::atoll(value) : 4000000;
            return static_cast<std::uint64_t>((std::max)(count, 0LL));
        }();
        return triangles;
    }

    std::int32_t Millimetres(float value)
    {
        return static_cast<std::int32_t>(std::lround(std::clamp(value, -1.0e6f, 1.0e6f) * 1000.0f));
    }
}

std::size_t WindPass::KeyHash::operator()(const Key& key) const noexcept
{
    std::uint64_t hash = reinterpret_cast<std::uintptr_t>(key.source) ^ (key.sourceID << 20);
    hash = hash * 31 + key.variant;
    hash = hash * 31 + key.band;

    for(const std::int32_t value : key.frame)
    {
        hash = hash * 1099511628211ull + static_cast<std::uint32_t>(value);
    }

    return static_cast<std::size_t>(Hash(hash)) ^ static_cast<std::size_t>(hash);
}

bool WindPass::Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary)
{
    if(m_initialized)
    {
        return true;
    }

    const Shader* shader = shaderLibrary.Load({"WindDeform.hlsl", "CSMain", ShaderStage::Compute});

    if(!shader)
    {
        Log::Error("Foliage wind: WindDeform.hlsl did not compile.");
        return false;
    }

    ComputePipelineDescription description;
    description.computeShader = shader;
    description.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    // A Thread Set cell's spans' amplitudes this frame (other poses bind their constants there, unread).
    description.rootParameters.push_back({RootParameterType::ShaderResource, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    description.persistentCache = true;

    if(!m_pipeline.Initialize(device, description))
    {
        Log::Error("Foliage wind: the pose pipeline could not be created.");
        return false;
    }

    // Mega Geometry: poses of clustered sources gather their positions in cluster order for their cluster builds
    // (ENGINE_WIND_CLUSTER_POSES=0: they refit like without Mega Geometry).
    const char* clusterPoses = std::getenv("ENGINE_WIND_CLUSTER_POSES");

    if(RayClusters::Enabled() && !(clusterPoses && std::string_view(clusterPoses) == "0"))
    {
        const Shader* gather = shaderLibrary.Load({"WindClusterGather.hlsl", "CSMain", ShaderStage::Compute});
        ComputePipelineDescription gatherDescription;
        gatherDescription.computeShader = gather;
        gatherDescription.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
        gatherDescription.persistentCache = true;

        if(!gather || !m_gatherPipeline.Initialize(device, gatherDescription))
        {
            Log::Warning("Foliage wind: the cluster gather pipeline could not be created; wind poses refit instead.");
        }
        else
        {
            m_gatherReady = true;
        }
    }

    if(const char* value = std::getenv("ENGINE_WIND_POSES"); value && *value)
    {
        m_variants = static_cast<std::uint32_t>(std::clamp(std::atoi(value), 1, 32));
    }

    m_initialized = true;
    return true;
}

void WindPass::Shutdown()
{
    m_poses.clear();
    m_retired.clear();
    m_moved.clear();
    m_bytes = 0;
    m_pipeline.Shutdown();
    m_gatherPipeline.Shutdown();
    m_gatherReady = false;
    m_clusterSources.clear();
    m_initialized = false;
}

void WindPass::PoseMeshDeleter::operator()(Mesh* mesh) const noexcept
{
    if(mesh)
    {
        mesh->Shutdown();
        delete mesh;
    }
}

void WindPass::Retire(PoseMesh mesh)
{
    if(mesh)
    {
        m_retired.push_back({std::move(mesh), m_frame});
    }
}

void WindPass::Clear()
{
    for(auto& [key, pose] : m_poses)
    {
        Retire(std::move(pose.mesh));
    }

    m_poses.clear();
    m_bytes = 0;
    m_promotions.clear();
    m_plantBands.clear();
    m_offerTable.clear();
    m_offerList.clear();
}

void WindPass::SetPromotionLimits(std::uint32_t plants, std::uint64_t triangles) noexcept
{
    m_promotionPlants = plants;
    m_promotionTriangles = triangles;
}

void WindPass::Offer(std::uint32_t index, std::uint32_t plant, float pixels, std::uint64_t triangles)
{
    if(index == UINT32_MAX)
    {
        return;
    }

    if(index >= m_offerTable.size())
    {
        m_offerTable.resize(static_cast<std::size_t>(index) + 1);
    }

    OfferEntry& entry = m_offerTable[index];

    if(!entry.listed)
    {
        entry.plant = plant;
        entry.offered = {pixels, triangles};
        entry.listed = true;
        m_offerList.push_back(index);
        return;
    }

    entry.offered.pixels = (std::max)(entry.offered.pixels, pixels);
    entry.offered.triangles += triangles;
}

void WindPass::UpdatePromotions(float seconds)
{
    // The plants that move the most pixels first, while they fit both caps (a plant over the triangle budget is skipped
    // for smaller ones after it).
    std::vector<std::pair<std::uint32_t, Offered>> offers;
    offers.reserve(m_offerList.size());

    for(const std::uint32_t index : m_offerList)
    {
        OfferEntry& entry = m_offerTable[index];
        offers.emplace_back(entry.plant, entry.offered);
        entry.listed = false;
    }

    m_offerList.clear();
    const auto first = [](const auto& a, const auto& b)
        { return a.second.pixels != b.second.pixels ? a.second.pixels > b.second.pixels : a.first < b.first; };

    // Only the front is read (thousands of plants offer, a few hundred are taken): it is sorted first, and the rest only when
    // the triangle budget skips past it.
    const std::size_t front = (std::min)(offers.size(), static_cast<std::size_t>(m_promotionPlants) * 4 + 64);
    std::nth_element(offers.begin(), offers.begin() + static_cast<std::ptrdiff_t>(front), offers.end(), first);
    std::sort(offers.begin(), offers.begin() + static_cast<std::ptrdiff_t>(front), first);
    bool restSorted = front == offers.size();

    for(auto& [plant, promotion] : m_promotions)
    {
        promotion.wanted = false;
    }

    std::uint32_t plants = 0;
    std::uint64_t triangles = 0;

    for(std::size_t index = 0; index < offers.size(); ++index)
    {
        if(plants >= m_promotionPlants)
        {
            break;
        }

        // Past the front only plants within the budget left can still be taken.
        if(index == front && !restSorted)
        {
            const std::uint64_t left = m_promotionTriangles - triangles;
            const auto rest = std::remove_if(offers.begin() + static_cast<std::ptrdiff_t>(front), offers.end(),
                [&](const auto& offer) { return offer.second.triangles > left; });
            offers.erase(rest, offers.end());
            std::sort(offers.begin() + static_cast<std::ptrdiff_t>(front), offers.end(), first);
            restSorted = true;

            if(index >= offers.size())
            {
                break;
            }
        }

        const auto& [plant, offered] = offers[index];

        if(triangles + offered.triangles > m_promotionTriangles)
        {
            continue;
        }

        ++plants;
        triangles += offered.triangles;
        m_promotions[plant].wanted = true;
    }

    // Blend towards own poses or back; a plant blended out returns to the shared poses.
    const float step = (std::max)(seconds, 0.0f) / PromotionBlendSeconds;

    for(auto entry = m_promotions.begin(); entry != m_promotions.end();)
    {
        Promotion& promotion = entry->second;
        promotion.blend = std::clamp(promotion.blend + (promotion.wanted ? step : -step), 0.0f, 1.0f);

        if(!promotion.wanted && promotion.blend <= 0.0f)
        {
            entry = m_promotions.erase(entry);
            continue;
        }

        ++entry;
    }
}

float WindPass::Movement(const Mesh& source, float strength, float height)
{
    return Movement(source, source.GetWindParameters(), source.GetWindReach(), strength, height);
}

float WindPass::Movement(const Mesh& source, const MeshWindParameters& wind, float reach, float strength, float height)
{
    const float gentle = (std::min)(strength, 1.5f);
    float movement = 0.0f;

    if(wind.profile == MeshWindProfile::Foliage)
    {
        movement = (0.012f * 1.35f * wind.bend + 0.015f * 1.3f * wind.branches) * height * strength +
            0.03f * wind.flutter * (std::min)(strength, 1.0f);
    }
    else if(wind.profile == MeshWindProfile::Thread)
    {
        movement = strength;
    }
    else if(wind.profile == MeshWindProfile::ClothRipple)
    {
        const MeshBounds& bounds = source.GetBounds();
        const float size = (std::max)({bounds.max.x - bounds.min.x, bounds.max.y - bounds.min.y, bounds.max.z - bounds.min.z});
        movement = 0.05f * size * gentle;
    }

    return (std::min)(movement, reach);
}

Mesh* WindPass::Acquire(const Request& request, ID3D12Device* device, DescriptorHeap& descriptorHeap)
{
    const bool foliage = request.source && (request.source->GetWindParameters().profile == MeshWindProfile::Foliage ||
        (request.adopted && request.adopted->profile == MeshWindProfile::Foliage));

    if(!foliage)
    {
        return AcquireKeyed(request, false, true, device, descriptorHeap);
    }

    // A promoted plant's part takes its own pose, the shared one until that is ready; any other its shared pose, or an own
    // pose left from a promotion while the shared one is made (at blend 0 the two are the same).
    if(m_promotions.contains(request.seed))
    {
        Mesh* const pose = AcquireKeyed(request, true, true, device, descriptorHeap);
        return pose ? pose : AcquireKeyed(request, false, true, device, descriptorHeap);
    }

    Mesh* const pose = AcquireKeyed(request, false, true, device, descriptorHeap);
    return pose ? pose : AcquireKeyed(request, true, false, device, descriptorHeap);
}

Mesh* WindPass::AcquireKeyed(const Request& request, bool own, bool create, ID3D12Device* device,
    DescriptorHeap& descriptorHeap)
{
    const bool thread = request.source && request.source->GetWindParameters().profile == MeshWindProfile::Thread;
    const bool adopted = request.adopted && request.adopted->profile == MeshWindProfile::Foliage;

    if(!m_initialized || !request.source || (request.source->GetWindStreamDescriptorIndex() == UINT_MAX && !adopted) ||
        (!thread && !(request.strength >= 0.5f * BandStrengths[0])))
    {
        return nullptr;
    }

    // Thread Set cells: their own pose each, within the frame's triangle budget.
    if(thread)
    {
        const std::uint64_t triangles = request.source->GetIndexCount() / 3;

        if(m_threadTriangles + triangles > ThreadTriangleBudget())
        {
            return nullptr;
        }

        m_threadTriangles += triangles;
    }

    std::uint32_t band = 0;

    for(std::uint32_t candidate = 1; candidate < BandCount; ++candidate)
    {
        if(std::abs(BandStrengths[candidate] - request.strength) < std::abs(BandStrengths[band] - request.strength))
        {
            band = candidate;
        }
    }

    // Hysteresis: a plant keeps its band until its wind is a fifth of the gap past the midpoint to the nearest one.
    if(!thread && !own)
    {
        PlantBand& kept = m_plantBands[request.seed];

        if(kept.frame + 2 >= m_frame && kept.band != band && kept.band < BandCount)
        {
            const float gap = std::abs(BandStrengths[band] - BandStrengths[kept.band]);
            const bool past = std::abs(BandStrengths[kept.band] - request.strength) >
                std::abs(BandStrengths[band] - request.strength) + 0.2f * gap;
            band = past ? band : kept.band;
        }

        kept.band = band;
        kept.frame = m_frame;
    }

    const bool foliage = adopted || request.source->GetWindParameters().profile == MeshWindProfile::Foliage;
    // The plant's variant: its shared pose, and the values a promoted plant's own pose (by slot) starts from.
    const std::uint32_t variant = Hash(request.seed * 0x9E3779B97F4A7C15ull + 17) % m_variants;
    Key key;
    key.source = request.source;
    key.sourceID = request.source->GetLevelID();
    key.variant = thread ? 0u : own ? OwnVariant : variant;
    key.band = thread || own ? 0u : band;

    if(thread)
    {
        key.frame[0] = static_cast<std::int32_t>(request.slot & 0xFFFFFFFFull);
        key.frame[1] = static_cast<std::int32_t>(static_cast<std::uint64_t>(request.slot) >> 32);
    }

    // Foliage poses bend about the plant (its base and height, which all its part meshes share); cloth about its own bounds.
    // An own pose is its slot's alone.
    if(own)
    {
        key.frame[0] = static_cast<std::int32_t>(request.slot & 0xFFFFFFFFull);
        key.frame[1] = static_cast<std::int32_t>(static_cast<std::uint64_t>(request.slot) >> 32);
        key.frame[2] = Millimetres(request.height);
    }
    else if(foliage)
    {
        key.frame[0] = Millimetres(request.base.x);
        key.frame[1] = Millimetres(request.base.y);
        key.frame[2] = Millimetres(request.base.z);
        key.frame[3] = Millimetres(request.height);
    }

    const auto found = m_poses.find(key);

    if(found != m_poses.end())
    {
        Pose& pose = found->second;

        // The source was replaced in place: the pose goes, and a new one is made below on a later frame.
        if(pose.sourceVertices != request.source->GetVertexBufferResource())
        {
            m_bytes -= pose.bytes;
            Retire(std::move(pose.mesh));
            m_poses.erase(found);
            return nullptr;
        }

        pose.requestedFrame = m_frame;
        pose.liveStrength = request.strength;
        pose.liveDirection = request.direction;

        if(pose.own)
        {
            m_promotedTriangles += request.source->GetIndexCount() / 3;
        }

        return pose.movedFrame == m_frame ? pose.mesh.get() : nullptr;
    }

    const std::uint64_t vertices = request.source->GetVertexCount();
    const bool morph = request.source->GetLevelMorphDescriptorIndex() != UINT_MAX;
    const std::uint64_t bytes = vertices * (sizeof(PackedVertex) + 12 + (morph ? 16 : 0));

    if(!create || m_createdThisFrame >= PosesPerFrame || m_bytes + bytes > PoseBudgetBytes())
    {
        return nullptr;
    }

    PoseMesh mesh(new Mesh());

    if(!mesh->InitializeWindPose(device, descriptorHeap, *request.source, adopted ? request.adopted : nullptr,
        adopted ? AdoptedReach(*request.adopted, request.height) : 0.0f))
    {
        return nullptr;
    }

    Pose pose;
    pose.mesh = std::move(mesh);
    pose.sourceVertices = request.source->GetVertexBufferResource();
    pose.strength = BandStrengths[band];
    // The variant's phase, the same in every band: a plant moving to another band keeps its motion's timing.
    pose.phase = static_cast<float>(variant) * 2.39996323f;
    // The pose's own sway direction (its mesh space): spread around the circle by variant.
    const float angle = static_cast<float>(variant) * 2.39996323f + 0.4f;
    pose.direction = {std::cos(angle), 0.0f, std::sin(angle)};
    pose.requestedFrame = m_frame;
    pose.bytes = bytes;
    pose.threadSlot = thread ? request.slot : SIZE_MAX;
    pose.own = own;
    pose.plant = request.seed;
    pose.liveStrength = request.strength;
    pose.liveDirection = request.direction;
    pose.wind = adopted ? *request.adopted : request.source->GetWindParameters();
    pose.motion = request.motion;
    pose.reach = adopted ? AdoptedReach(*request.adopted, request.height) : request.source->GetWindReach();

    if(foliage)
    {
        pose.base = request.base;
        pose.height = request.height;
    }
    else if(!thread)
    {
        // Cloth: away from its fixed side, across its bounds (MeshWind's AnalyzeCloth), leaning to a side off that axis.
        const MeshBounds& bounds = request.source->GetBounds();
        const Vector3 size = bounds.max - bounds.min;

        switch(request.source->GetWindParameters().anchor)
        {
        case MeshWindAnchor::Top:
            pose.direction = {0.0f, -1.0f, 0.0f};
            pose.height = size.y;
            break;
        case MeshWindAnchor::Back:
            pose.direction = {0.0f, 0.0f, 1.0f};
            pose.height = size.z;
            break;
        case MeshWindAnchor::Front:
            pose.direction = {0.0f, 0.0f, -1.0f};
            pose.height = size.z;
            break;
        case MeshWindAnchor::Left:
            pose.direction = {1.0f, 0.0f, 0.0f};
            pose.height = size.x;
            break;
        case MeshWindAnchor::Right:
            pose.direction = {-1.0f, 0.0f, 0.0f};
            pose.height = size.x;
            break;
        }
    }

    // Mega Geometry: the pose keeps its positions in cluster order too, and its BLAS is built from clusters.
    if(m_gatherReady)
    {
        if(auto clusters = FindClusterSource(*request.source, device, descriptorHeap);
            clusters && pose.mesh->InitializeWindClusters(device, descriptorHeap, clusters->clusters,
                clusters->corners.GetGPUAddress(), clusters))
        {
            pose.bytes += clusters->clusters->positions.size() * sizeof(float);
            pose.clusters = std::move(clusters);
        }
    }

    m_bytes += pose.bytes;
    ++m_createdThisFrame;
    m_poses.emplace(key, std::move(pose));
    return nullptr;
}

std::shared_ptr<WindPass::ClusterSource> WindPass::FindClusterSource(const Mesh& source, ID3D12Device* device,
    DescriptorHeap& descriptorHeap)
{
    const std::shared_ptr<const RayClusters>& clusters = source.GetRayClustersShared();

    if(!clusters || clusters->clusters.empty() || clusters->vertices.size() * 3 != clusters->positions.size() ||
        clusters->corners.size() != source.GetIndexCount())
    {
        return nullptr;
    }

    if(const auto found = m_clusterSources.find(clusters.get()); found != m_clusterSources.end())
    {
        if(auto shared = found->second.lock())
        {
            return shared;
        }
    }

    auto created = std::make_shared<ClusterSource>();
    created->clusters = clusters;

    if(!created->vertices.InitializeGPUWritable(device, clusters->vertices.size() * sizeof(std::uint32_t)) ||
        !created->vertices.CreateRawSRV(device, descriptorHeap) ||
        !created->corners.InitializeGPUWritable(device, (clusters->corners.size() + 3) / 4 * 4))
    {
        return nullptr;
    }

    // Sources go and come: expired entries are dropped as new ones are made.
    std::erase_if(m_clusterSources, [](const auto& entry) { return entry.second.expired(); });
    m_clusterSources[clusters.get()] = created;
    return created;
}

void WindPass::UploadClusterSource(ClusterSource& source, ID3D12GraphicsCommandList* commandList)
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;

    if(FAILED(commandList->GetDevice(IID_PPV_ARGS(device.GetAddressOf()))))
    {
        return;
    }

    const RayClusters& clusters = *source.clusters;
    const std::uint64_t vertexBytes = clusters.vertices.size() * sizeof(std::uint32_t);
    const std::uint64_t cornerBytes = clusters.corners.size();

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = (vertexBytes + 255) / 256 * 256 + cornerBytes;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    auto upload = std::make_shared<Microsoft::WRL::ComPtr<ID3D12Resource>>();
    std::byte* mapped = nullptr;

    if(FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr, IID_PPV_ARGS(upload->GetAddressOf()))) ||
        FAILED((*upload)->Map(0, nullptr, reinterpret_cast<void**>(&mapped))))
    {
        return;
    }

    MemoryReleaseLog::Watch(upload->Get(), "Wind");
    const std::uint64_t cornerOffset = (vertexBytes + 255) / 256 * 256;
    std::memcpy(mapped, clusters.vertices.data(), vertexBytes);
    std::memcpy(mapped + cornerOffset, clusters.corners.data(), cornerBytes);
    (*upload)->Unmap(0, nullptr);

    for(Buffer* buffer : {&source.vertices, &source.corners})
    {
        buffer->AssumeDecayedToCommon();
        buffer->Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
    }

    commandList->CopyBufferRegion(source.vertices.GetResource(), 0, upload->Get(), 0, vertexBytes);
    commandList->CopyBufferRegion(source.corners.GetResource(), 0, upload->Get(), cornerOffset, cornerBytes);

    for(Buffer* buffer : {&source.vertices, &source.corners})
    {
        buffer->Transition(commandList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    MeshArena::ReleaseAfterRecording(std::move(upload));
    source.uploaded = true;
}

const std::vector<Mesh*>& WindPass::Record(ID3D12GraphicsCommandList4* commandList, DescriptorHeap& descriptorHeap,
    UploadBuffer& uploadBuffer, const WindFrameRequest& request, const WindSway& sway)
{
    ++m_frame;
    m_createdThisFrame = 0;
    m_threadTriangles = 0;
    m_threadPoses = 0;
    m_promotedTriangles = 0;
    m_movedTriangles = 0;
    m_moved.clear();
    UpdatePromotions(request.deltaSeconds);

    std::erase_if(m_retired, [&](const Retired& retired) { return retired.frame + RetiredFrames < m_frame; });

    if((m_frame & 255u) == 0u)
    {
        std::erase_if(m_plantBands, [&](const auto& entry) { return entry.second.frame + 600 < m_frame; });
    }

    for(auto entry = m_poses.begin(); entry != m_poses.end();)
    {
        if(entry->second.requestedFrame + UnusedPoseFrames < m_frame)
        {
            m_bytes -= entry->second.bytes;
            Retire(std::move(entry->second.mesh));
            entry = m_poses.erase(entry);
            continue;
        }

        ++entry;
    }

    if(!m_initialized || !commandList)
    {
        return m_moved;
    }

    struct Job
    {
        Mesh* mesh = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS constants = 0;
        D3D12_GPU_VIRTUAL_ADDRESS spans = 0;
        std::uint32_t groups = 0;
        // Mega Geometry: its gather (0: none).
        D3D12_GPU_VIRTUAL_ADDRESS gather = 0;
        std::uint32_t gatherGroups = 0;
    };

    std::vector<Job> jobs;

    for(auto& [key, pose] : m_poses)
    {
        // Only poses asked for last frame move (the others are not drawn).
        if(pose.requestedFrame + 1 < m_frame)
        {
            continue;
        }

        Mesh& mesh = *pose.mesh;
        const bool consecutive = pose.movedFrame + 1 == m_frame;
        // A thread cell's spans this frame (none: its slot is no thread cell any more, and the pose goes unused).
        std::span<const float> amplitudes;

        if(pose.threadSlot != SIZE_MAX)
        {
            ++m_threadPoses;
            amplitudes = sway.FindThreadAmplitudes(pose.threadSlot);

            if(amplitudes.empty() || amplitudes.size() / WindSway::ThreadAmplitudeFloats != key.source->GetThreadWindSpans().size() / 16)
            {
                continue;
            }
        }

        // A promoted plant's own pose: from the shared pose's strength and direction to its own wind's, by its blend (an
        // own pose whose plant dropped out entirely holds the shared values until it goes unused).
        float strength = pose.strength;
        Vector3 direction = pose.direction;

        if(pose.own)
        {
            const auto promotion = m_promotions.find(pose.plant);
            const float blend = promotion != m_promotions.end() ? promotion->second.blend : 0.0f;
            const float smooth = blend * blend * (3.0f - 2.0f * blend);
            strength = pose.strength + (pose.liveStrength - pose.strength) * smooth;
            direction = pose.direction + (pose.liveDirection - pose.direction) * smooth;
            const float length = std::sqrt(direction.x * direction.x + direction.z * direction.z);
            direction = length > 1.0e-4f ? Vector3{direction.x / length, 0.0f, direction.z / length} : pose.direction;
        }

        const Mesh& source = *key.source;
        const MeshWindParameters& wind = pose.wind;
        WindDeformConstants constants;
        constants.sourceVertices = source.GetVertexBufferDescriptorIndex();
        constants.windStream = source.GetWindStreamDescriptorIndex();
        constants.sourceMorph = source.GetLevelMorphDescriptorIndex();
        constants.vertexCount = static_cast<std::uint32_t>(mesh.GetVertexCount());
        const Mesh::WindPoseTargets targets = mesh.GetWindPoseTargets();
        constants.targetVertices = targets.vertices;
        constants.targetPrevious = targets.previous;
        constants.targetMorph = targets.morph;
        constants.profile = static_cast<std::uint32_t>(wind.profile);
        constants.time = static_cast<float>(std::fmod(request.seconds, 3600.0));
        constants.strength = strength;
        constants.reach = pose.reach;
        constants.first = consecutive ? 0u : 1u;
        constants.frameBase[0] = pose.base.x;
        constants.frameBase[1] = pose.base.y;
        constants.frameBase[2] = pose.base.z;
        constants.frameHeight = pose.height;
        constants.direction[0] = direction.x;
        constants.direction[1] = direction.y;
        constants.direction[2] = direction.z;
        constants.phase = pose.phase;
        // Cloth leans off its axis: up for a cloth fixed at a side, sideways for one hanging from its top.
        const bool vertical = std::abs(pose.direction.y) > 0.5f;
        constants.side[0] = vertical ? 0.6f : 0.0f;
        constants.side[1] = vertical ? 0.0f : 1.0f;
        constants.side[2] = vertical ? 0.8f : 0.0f;
        constants.widening = source.GetThreadWideningDescriptorIndex();
        constants.bend = wind.bend;
        constants.branches = wind.branches;
        constants.flutter = wind.flutter;
        constants.trunkHertz = pose.motion.trunkHertz;
        constants.rigidity = pose.motion.rigidity;
        constants.branchHertz = pose.motion.branchHertz;
        constants.branchAmplitude = pose.motion.branchAmplitude;

        // Paused wind: a pose moved twice in a row with these constants (its previous positions equal its current) stays.
        // The whole constants decide, not the time alone: a promoted plant's blend or live wind may still differ.
        std::array<std::uint32_t, 64> words{};
        static_assert(sizeof(constants) <= sizeof(words));
        std::memcpy(words.data(), &constants, sizeof(constants));
        const bool same = consecutive && words == pose.lastConstants;

        if(same && pose.settled)
        {
            pose.movedFrame = m_frame;
            continue;
        }

        const D3D12_GPU_VIRTUAL_ADDRESS address = uploadBuffer.Allocate(&constants, sizeof(constants),
            D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
        const D3D12_GPU_VIRTUAL_ADDRESS spans = amplitudes.empty() ? address :
            uploadBuffer.Allocate(amplitudes.data(), amplitudes.size() * sizeof(float), 256);

        if(address == 0 || spans == 0)
        {
            continue;
        }

        Job job{&mesh, address, spans, (constants.vertexCount + 63) / 64};

        if(pose.clusters)
        {
            if(!pose.clusters->uploaded)
            {
                UploadClusterSource(*pose.clusters, commandList);
            }

            WindClusterGatherConstants gather;
            gather.poseVertices = mesh.GetVertexBufferDescriptorIndex();
            gather.clusterVertices = pose.clusters->vertices.GetDescriptorIndex();
            gather.clusterPositions = mesh.GetWindClusterPositionsUAV();
            gather.clusterVertexCount = static_cast<std::uint32_t>(pose.clusters->clusters->vertices.size());
            job.gather = pose.clusters->uploaded ? uploadBuffer.Allocate(&gather, sizeof(gather),
                D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT) : 0;
            job.gatherGroups = (gather.clusterVertexCount + 63) / 64;
        }

        jobs.push_back(job);
        pose.settled = same;
        pose.lastConstants = words;
        pose.movedTime = request.seconds;
        pose.movedFrame = m_frame;
        m_moved.push_back(&mesh);
        m_movedTriangles += mesh.GetIndexCount() / 3;
    }

    // Every pose's writes in one go: the transitions together, the dispatches back to back (each writes only its own pose,
    // so they overlap on the GPU), then the transitions back.
    if(!jobs.empty())
    {
        ID3D12DescriptorHeap* heaps[] = {descriptorHeap.GetHeap()};
        commandList->SetDescriptorHeaps(1, heaps);
        m_pipeline.Bind(commandList);

        for(const Job& job : jobs)
        {
            job.mesh->BeginWindPoseWrites(commandList);
        }

        for(const Job& job : jobs)
        {
            commandList->SetComputeRootConstantBufferView(0, job.constants);
            commandList->SetComputeRootShaderResourceView(1, job.spans);
            commandList->Dispatch(job.groups, 1, 1);
        }

        for(const Job& job : jobs)
        {
            job.mesh->EndWindPoseWrites(commandList);
        }

        // Mega Geometry: each clustered pose's positions in cluster order, from the vertices just written (readable now).
        bool gathered = false;

        for(const Job& job : jobs)
        {
            if(job.gather == 0)
            {
                continue;
            }

            if(!gathered)
            {
                m_gatherPipeline.Bind(commandList);
                gathered = true;
            }

            job.mesh->BeginWindClusterWrites(commandList);
            commandList->SetComputeRootConstantBufferView(0, job.gather);
            commandList->Dispatch(job.gatherGroups, 1, 1);
        }

        for(const Job& job : jobs)
        {
            if(job.gather != 0)
            {
                job.mesh->EndWindClusterWrites(commandList);
                job.mesh->SetWindClustersReady();
            }
        }
    }

    return m_moved;
}
