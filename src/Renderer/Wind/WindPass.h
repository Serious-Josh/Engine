#pragma once

#include "Math/Vector3.h"
#include "assets/MeshWind.h"
#include "Renderer/Buffer.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/Wind/WindField.h"

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include <d3d12.h>

class DescriptorHeap;
class Mesh;
struct RayClusters;
class WindSway;
class ShaderLibrary;
class UploadBuffer;

// Foliage wind (build/wind/RC_Brief.md steps 2 and 8): shared wind poses. A pose is a copy of one mesh level whose vertices
// the GPU bends every frame (WindDeform.hlsl), drawn and traced in place of that level by the instances that use it: K
// poses per (level, strength band, plant frame), each moving out of step with the others, so neighbouring trees of one mesh
// do not move alike. An instance takes the pose of its own variant (a hash of its slot) and of its wind's band; where the
// largest movement would cover less than half a pixel it keeps the level itself. Poses move in their meshes' own space
// (the instance's transform adds its own sway); their BLASes are refit every frame (RayTracingSceneResources::RefitLevel).
//
// Per frame, at the start of the level selection: Record moves every pose requested last frame (one dispatch each), then
// the selection asks Request for this frame's; a pose is usable once it was moved this frame.
class WindPass
{
    public:
    // Variants per (level, band, frame); the brief also measures 4 (ENGINE_WIND_POSES).
    static constexpr std::uint32_t DefaultVariants = 8;
    // Strength bands: a pose's strength is its band's.
    static constexpr std::uint32_t BandCount = 4;

    struct Request
    {
        // The level (or full-detail mesh) the instance would draw; it must have a wind stream.
        const Mesh* source = nullptr;
        // The instance's slot (its variant).
        std::size_t slot = 0;
        // WindSway::SlotWind: strength, the plant frame and its own wind direction (unused by shared poses).
        float strength = 0.0f;
        Vector3 base{0.0f, 0.0f, 0.0f};
        float height = 0.0f;
        // The plant's number (SlotWind::seed): it picks the pose variant, so a plant's parts move together. Thread Set
        // cells pick by slot.
        std::uint32_t seed = 0;
        // A part without a stream adopted by a foliage group (WindSway): the group's wind, else null (the source's own).
        const MeshWindParameters* adopted = nullptr;
        // The plant's own wind direction in its meshes' space (SlotWind::direction): a promoted plant's pose bends along it.
        Vector3 direction{1.0f, 0.0f, 0.0f};
        // How the plant moves by its size and trunk (SlotWind::motion): a new pose takes its requester's.
        WindPlantMotion motion;
    };

    // Promotion (step 9): the plants whose wind moves the most pixels, at most `plants` of them and `triangles` triangles of
    // poses a frame, get poses of their own: at their own wind strength and direction instead of the nearest band's and a
    // variant's, blending from the shared pose's values to their own over PromotionBlendSeconds (and back when they drop out).
    // Project Settings (rendering.wind).
    void SetPromotionLimits(std::uint32_t plants, std::uint64_t triangles) noexcept;
    // A foliage plant's pose wants to move `pixels` this frame, with `triangles` triangles (Offer once per part). `index`: the
    // plant's dense number this frame (WindSway::SlotWind::group), `plant` its own (seed).
    void Offer(std::uint32_t index, std::uint32_t plant, float pixels, std::uint64_t triangles);
    static constexpr float PromotionBlendSeconds = 1.0f;

    bool Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary);
    bool IsInitialized() const noexcept { return m_initialized; }
    void Shutdown();

    // Moves the poses requested last frame for this frame's wind (`request`; a Thread Set cell's pose with its spans'
    // amplitudes from `sway`), and retires poses unused for a while. Records on `commandList` (the level selection's, before
    // its BLAS builds). The returned poses' BLASes need refitting.
    const std::vector<Mesh*>& Record(ID3D12GraphicsCommandList4* commandList, DescriptorHeap& descriptorHeap,
        UploadBuffer& uploadBuffer, const WindFrameRequest& request, const WindSway& sway);

    // The pose for `request`, if it was moved this frame (null otherwise: the instance draws its level). Creates a missing one
    // within a budget of new poses per frame and of memory; it is usable from the frame after next. A Thread Set cell's pose
    // is its own (its spans swing in the wind at its place), within a budget of triangles per frame (the near cells, which
    // pass the half-pixel test first, ENGINE_WIND_THREAD_TRIANGLES).
    Mesh* Acquire(const Request& request, ID3D12Device* device, DescriptorHeap& descriptorHeap);

    // The most a pose of `source` at `strength` moves a vertex, in mesh units (for the half-pixel test). For a Thread Set cell
    // `strength` is that movement already (WindSway::SlotWind).
    static float Movement(const Mesh& source, float strength, float height);
    // The same with `wind` and `reach` in place of the source's own (an adopted part: Request::adopted).
    static float Movement(const Mesh& source, const MeshWindParameters& wind, float reach, float strength, float height);
    // The reach of an adopted part's pose: the foliage share of the plant's height.
    static float AdoptedReach(const MeshWindParameters& wind, float height) { return MeshWind::Reach(wind, height); }

    // Drops every pose (another scene: their sources may go). Their memory goes after the frames that may still use them.
    void Clear();

    std::size_t GetPoseCount() const noexcept { return m_poses.size(); }
    // Memory expansion phase C (warm cache eviction): whether a pose was made from the mesh (or level) with this
    // Mesh::GetLevelID; such a pose may still read its source, so the scene catalog does not free it yet.
    bool ReferencesSource(std::uint64_t levelID) const
    {
        for(const auto& [key, pose] : m_poses)
        {
            if(key.sourceID == levelID)
            {
                return true;
            }
        }

        return false;
    }
    std::uint64_t GetPoseBytes() const noexcept { return m_bytes; }
    std::uint32_t GetVariants() const noexcept { return m_variants; }
    // Poses moved this frame (Record), and their triangles (each pose's BLAS is refit).
    std::size_t GetMovedCount() const noexcept { return m_moved.size(); }
    std::uint64_t GetMovedTriangles() const noexcept { return m_movedTriangles; }
    // Promoted plants (blending in, in, or blending out) and their poses' triangles moved last frame.
    std::size_t GetPromotedCount() const noexcept { return m_promotions.size(); }
    std::uint64_t GetPromotedTriangles() const noexcept { return m_promotedTriangles; }
    // Thread Set cell poses, and their triangles asked for this frame.
    std::size_t GetThreadPoseCount() const noexcept { return m_threadPoses; }
    // Mega Geometry: the poses whose BLAS is built from clusters.
    std::size_t GetClusterPoseCount() const noexcept
    {
        std::size_t count = 0;

        for(const auto& [key, pose] : m_poses)
        {
            count += pose.clusters ? 1u : 0u;
        }

        return count;
    }
    std::uint64_t GetThreadTriangles() const noexcept { return m_threadTriangles; }

    private:
    struct Key
    {
        const Mesh* source = nullptr;
        std::uint64_t sourceID = 0;
        std::uint32_t variant = 0;
        std::uint32_t band = 0;
        std::int32_t frame[4] = {0, 0, 0, 0};

        bool operator==(const Key&) const = default;
    };

    struct KeyHash
    {
        std::size_t operator()(const Key& key) const noexcept;
    };

    struct ClusterSource;

    // A pose's mesh: Mesh and Buffer have no destructors, so a pose's buffers and descriptors go only through
    // Mesh::Shutdown; the deleter calls it wherever a pose mesh goes (retired, cleared, WindPass shut down).
    struct PoseMeshDeleter
    {
        void operator()(Mesh* mesh) const noexcept;
    };
    using PoseMesh = std::unique_ptr<Mesh, PoseMeshDeleter>;

    struct Pose
    {
        PoseMesh mesh;
        // What the source was when the pose was made: a replaced source (same address, other buffers) makes it stale.
        ID3D12Resource* sourceVertices = nullptr;
        Vector3 base{0.0f, 0.0f, 0.0f};
        float height = 0.0f;
        float strength = 0.0f;
        float phase = 0.0f;
        Vector3 direction{1.0f, 0.0f, 0.0f};
        // The wind it bends with (the source's own, or its plant's for an adopted part) and how far it may move a vertex.
        MeshWindParameters wind;
        float reach = 0.0f;
        WindPlantMotion motion;
        // A Thread Set cell's pose: its slot (its spans' amplitudes), else SIZE_MAX.
        std::size_t threadSlot = SIZE_MAX;
        // A promoted plant's own pose: its plant, and its wind as last asked for (Acquire); strength, direction and phase
        // above are the shared pose's it blends from.
        bool own = false;
        std::uint32_t plant = 0;
        float liveStrength = 0.0f;
        Vector3 liveDirection{1.0f, 0.0f, 0.0f};
        // Mega Geometry: its source's clusters on the GPU (ClusterSource), its BLAS built from them (null: refit).
        std::shared_ptr<ClusterSource> clusters;
        std::uint64_t requestedFrame = 0;
        std::uint64_t movedFrame = 0;
        double movedTime = -1.0;
        bool settled = false;
        // The constants of its last move (paused wind: a pose moved twice with the same ones has previous equal to current).
        std::array<std::uint32_t, 64> lastConstants{};
        std::uint64_t bytes = 0;
    };

    struct Retired
    {
        PoseMesh mesh;
        std::uint64_t frame = 0;
    };

    void Retire(PoseMesh mesh);
    // Acquire for one pose: a foliage part's own (`own`, promoted) or shared one; `create` makes a missing one.
    Mesh* AcquireKeyed(const Request& request, bool own, bool create, ID3D12Device* device, DescriptorHeap& descriptorHeap);
    // Picks this frame's promoted plants from last frame's offers and moves their blends by `seconds`.
    void UpdatePromotions(float seconds);

    struct Promotion
    {
        // 0: its parts draw shared poses; 1: their own.
        float blend = 0.0f;
        bool wanted = false;
    };

    struct Offered
    {
        float pixels = 0.0f;
        std::uint64_t triangles = 0;
    };

    // Mega Geometry: a source mesh's ray clusters on the GPU, shared by its poses: each cluster vertex's mesh vertex (the
    // gather's map) and the clusters' local indices (the cluster builds' index buffers), uploaded once (Record).
    struct ClusterSource
    {
        std::shared_ptr<const RayClusters> clusters;
        Buffer vertices;
        Buffer corners;
        bool uploaded = false;

        // Buffer has no destructor: released with the last pose (or pose mesh) that keeps it.
        ~ClusterSource()
        {
            vertices.Shutdown();
            corners.Shutdown();
        }
    };
    std::shared_ptr<ClusterSource> FindClusterSource(const Mesh& source, ID3D12Device* device, DescriptorHeap& descriptorHeap);
    void UploadClusterSource(ClusterSource& source, ID3D12GraphicsCommandList* commandList);
    std::unordered_map<const RayClusters*, std::weak_ptr<ClusterSource>> m_clusterSources;
    ComputePipeline m_gatherPipeline;
    bool m_gatherReady = false;

    ComputePipeline m_pipeline;
    bool m_initialized = false;
    std::uint32_t m_variants = DefaultVariants;
    std::uint64_t m_frame = 0;
    std::uint32_t m_createdThisFrame = 0;
    std::uint64_t m_threadTriangles = 0;
    std::uint32_t m_promotionPlants = 256;
    std::uint64_t m_promotionTriangles = 2000000;
    std::unordered_map<std::uint32_t, Promotion> m_promotions;
    // Per plant (seed) the band it last took and when: it keeps it until its wind is well past the next band (hysteresis), so a
    // plant does not flick between poses while its wind hovers between two.
    struct PlantBand
    {
        std::uint32_t band = 0;
        std::uint64_t frame = 0;
    };
    std::unordered_map<std::uint32_t, PlantBand> m_plantBands;
    // This frame's offers by plant index (listed: offered this frame), and the indices offered.
    struct OfferEntry
    {
        std::uint32_t plant = 0;
        Offered offered;
        bool listed = false;
    };

    std::vector<OfferEntry> m_offerTable;
    std::vector<std::uint32_t> m_offerList;
    std::uint64_t m_promotedTriangles = 0;
    std::uint64_t m_movedTriangles = 0;
    std::size_t m_threadPoses = 0;
    std::uint64_t m_bytes = 0;
    std::unordered_map<Key, Pose, KeyHash> m_poses;
    std::vector<Retired> m_retired;
    std::vector<Mesh*> m_moved;
};
