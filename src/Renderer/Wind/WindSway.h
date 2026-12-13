#pragma once

#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Renderer/Wind/WindField.h"
#include "Scene/SceneIdentity.h"
#include "assets/MeshWind.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

class Mesh;
class Scene;
enum class MeshWindProfile : std::uint8_t;

// Foliage wind (build/wind/RC_Brief.md step 3): every plant and hanging object sways as a whole, as a transform of its own
// (RenderSlotTable's wind sway), which the rasterizer, the culling, the TLAS and the path tracer all read alike. CPU only.
//
// Objects whose meshes have a wind profile are grouped by where they stand: the meshes of one tree (trunk, branches, leaves)
// share their placement and sway as one. Each group is a damped spring driven by the wind at its crown (ambient wind,
// gusts, and AIR's simulated wind where it reaches): plants lean with the wind about the centre of their base, hanging
// objects swing about the centre of their top. Paused wind changes nothing, so nothing moves and motion vectors are zero.
class WindSway
{
    public:
    // What the shared poses (WindPass) need of a slot's group this frame.
    struct SlotWind
    {
        // The group's wind speed at its crown over 10 m/s (at most 2), over its stiffness.
        float strength = 0.0f;
        // The plant in its meshes' own space (the group's members share it): the centre of its base and its height.
        Vector3 base{0.0f, 0.0f, 0.0f};
        float height = 0.0f;
        // The wind direction in the meshes' own space (horizontal, unit; +X without wind).
        Vector3 direction{1.0f, 0.0f, 0.0f};
        // The plant's own number (its placement's hash): every part of one plant takes the same pose variant, so they move
        // together.
        std::uint32_t seed = 0;
        // A foliage group's wind (its parts' stiffness and largest strengths): what its adopted parts (meshes without wind
        // at the plant's placement, such as a split tree's trunk and branches) bend with. Profile None otherwise.
        MeshWindParameters foliage{MeshWindProfile::None};
        // The group's index (dense, stable until the groups are rebuilt; UINT32_MAX for thread cells).
        std::uint32_t group = UINT32_MAX;
        // How the plant moves by its size and trunk (its poses' trunk and branch motion).
        WindPlantMotion motion;
    };

    // AIR's wind at a group's crown, where the field simulates it (WindAirSampler): looked up by group.
    struct AirSample
    {
        Vector3 velocity{0.0f, 0.0f, 0.0f};
        // 0 outside the field (the ambient wind applies), 1 well inside it.
        float weight = 0.0f;
    };

    // Where the frame is seen from: the camera, and how many pixels one metre covers at one metre (perspective views only).
    // Update holds sway steps too small to see from there; without a view every step is set.
    struct View
    {
        Vector3 position{0.0f, 0.0f, 0.0f};
        float pixelsAtUnitDistance = 0.0f;
        float nearPlane = 0.1f;
    };

    void SetView(const std::optional<View>& view) noexcept { m_view = view; }

    // Sways the scene's wind objects for this frame (SetWindSway), or takes every sway away without a request.
    void Update(Scene& scene, const std::optional<WindFrameRequest>& request);

    // Valid after Update, until the next; null for a slot that is no wind object. For a Thread Set cell, `strength` is the most
    // its spans move a vertex this frame, in mesh units (WindPass::Movement).
    const SlotWind* Find(std::size_t slot) const;

    // Threads sway (W9): a Thread Set cell's spans this frame, in its mesh's own space: per span ThreadAmplitudeFloats floats
    // (WindDeform.hlsl's ThreadAmplitudes: the three modes' displacements, the roll, the flags, the span's axis, the strand's
    // offset from its bundle's centre line and the bundle's winding). Empty for a slot that is no thread cell. Valid after
    // Update, until the next.
    static constexpr std::size_t ThreadAmplitudeFloats = 24;
    std::span<const float> FindThreadAmplitudes(std::size_t slot) const;
    std::size_t GetThreadSlotCount() const noexcept { return m_threads.size(); }

    // The points AIR is sampled at (world space: one crown per group, in group order, then the thread cells' span points) and
    // their samples, which arrive a few frames later (kept per group; per point for threads).
    const std::vector<Vector3>& GetCrowns() const noexcept { return m_crowns; }
    std::uint64_t GetGroupRevision() const noexcept { return m_groupRevision; }
    void SetAirSamples(std::uint64_t groupRevision, const std::vector<AirSample>& samples);

    // The number of wind objects and groups this frame (Debug panel statistics).
    std::size_t GetSlotCount() const noexcept { return m_memberCount; }
    // The last Update's CPU time, and how many groups it swayed whole (the others bend in their poses only).
    float GetUpdateMicroseconds() const noexcept { return m_updateMicroseconds; }
    std::size_t GetSwayingGroupCount() const noexcept { return m_swayingGroups; }
    std::size_t GetHeldGroupCount() const noexcept { return m_heldGroups; }
    // Full regroupings, and partial ones (only the slots whose meshes changed: Refresh).
    std::uint64_t GetRebuildCount() const noexcept { return m_rebuilds; }
    std::uint64_t GetRefreshCount() const noexcept { return m_refreshes; }
    float GetRebuildMicroseconds() const noexcept { return m_rebuildMicroseconds; }
    // How many of those are adopted parts of split plants (meshes without wind: Rebuild).
    std::size_t GetAdoptedCount() const noexcept { return m_adopted; }
    std::size_t GetGroupCount() const noexcept { return m_liveGroups; }
    // Verification: whether the groups as kept from frame to frame (Refresh) are the ones a full rebuild makes now.
    bool MatchesFullRebuild(const Scene& scene, std::string* difference) const;

    private:
    // Where a group stands: its placement's translation on a centimetre grid, and its profile.
    struct GroupKey
    {
        std::int32_t x = 0;
        std::int32_t y = 0;
        std::int32_t z = 0;
        std::uint32_t profile = 0;

        bool operator==(const GroupKey&) const = default;
    };

    struct GroupKeyHash
    {
        std::size_t operator()(const GroupKey& key) const noexcept;
    };

    // A group's spring: its tilt (radians, as a horizontal vector in world space: the way its top leans) and how fast that
    // changes.
    struct Spring
    {
        float tilt[2] = {0.0f, 0.0f};
        float velocity[2] = {0.0f, 0.0f};
        std::uint64_t lastFrame = 0;
        // The tilt its members' sway was last set from (Update holds steps too small to see).
        float appliedTilt[2] = {0.0f, 0.0f};
        bool applied = false;
        // The wind it feels (horizontal, m/s): the wind at its crown through a low-pass near its own sway frequency, so a big
        // tree cannot follow a fast gust (and its poses' strength changes slowly).
        float wind[2] = {0.0f, 0.0f};
        bool windSet = false;
    };

    struct Group
    {
        GroupKey key;
        MeshWindProfile profile{};
        float stiffness = 1.0f;
        // Foliage: how far the whole plant leans (its parts' largest bend strength).
        float bend = 1.0f;
        // Foliage: the wind its adopted parts bend with (SlotWind::foliage).
        MeshWindParameters foliage{MeshWindProfile::None};
        // A member's placement (all members share it) and the group's bounds in the members' own space.
        Matrix4 model = Matrix4::Identity();
        Vector3 minimum{0.0f, 0.0f, 0.0f};
        Vector3 maximum{0.0f, 0.0f, 0.0f};
        // World space: where it turns (base or top centre), the point the wind is read at and its height.
        Vector3 pivot{0.0f, 0.0f, 0.0f};
        Vector3 crown{0.0f, 0.0f, 0.0f};
        float worldHeight = 0.0f;
        // Foliage: its trunk's radius (metres; 0 where its parts show none and its size estimates it) and its crown's width
        // (metres), and how it moves (PlantMotion).
        float trunkRadius = 0.0f;
        float crownWidth = 0.0f;
        WindPlantMotion motion;
        // Its slots with wind, and every slot it sways (those and its adopted parts, `adopted` of them: Recompute).
        std::vector<std::uint32_t> windMembers;
        std::vector<std::uint32_t> members;
        std::size_t adopted = 0;
        // Its spring (found on first use), and whether its members changed since its sway was last set (Recompute).
        Spring* spring = nullptr;
        bool fresh = true;
    };

    // A Thread Set cell (a mesh with the Thread profile): its spans swing on their own (WindDeform.hlsl), the cell itself
    // stays where it is.
    struct ThreadSlot
    {
        std::uint32_t slot = 0;
        const Mesh* mesh = nullptr;
        Matrix4 model = Matrix4::Identity();
        // Its spans' AIR points (PointsPerSpan per span, in span order) start at firstPoint among the thread points; the
        // first `points` of them fit the sampler (the rest read the ambient wind).
        std::uint32_t firstPoint = 0;
        std::uint32_t points = 0;
    };

    static GroupKey KeyOf(const Matrix4& model, MeshWindProfile profile);

    // Canopy shelter: under a forest's canopy the wind is far weaker (Cionco's exponential profile). A coarse map of the tall
    // plants' crowns: per cell the canopy's top (world height) and how much of the cell the crowns cover.
    struct Canopy
    {
        float cellSize = 4.0f;
        float originX = 0.0f;
        float originZ = 0.0f;
        std::uint32_t width = 0;
        std::uint32_t depth = 0;
        std::vector<float> top;
        std::vector<float> cover;
    };
    void RebuildCanopy();
    // The wind's share at a plant (its base and top, world space) below the canopy: 1 above it or in the open.
    float ShelterOf(const Vector3& base, float top, float strength) const;
    static std::uint64_t InputOf(const Scene& scene, const Mesh* mesh, std::size_t slot);
    // A slot joins its group (or the candidates for adoption at its placement; a thread cell only when `threads`), or leaves
    // them; either marks the groups it touches dirty.
    void Classify(const Scene& scene, std::size_t slot, bool threads);
    void Unclassify(std::size_t slot);
    // A group's members, adopted parts, bounds and wind from its slots with wind and its placement's candidates.
    void Recompute(const Scene& scene, std::uint32_t index);
    void RecomputeDirty(const Scene& scene);
    // Regroups only the changed slots; false when they need the full rebuild (thread cells).
    bool Refresh(const Scene& scene, std::span<const std::uint32_t> changed);
    void Rebuild(const Scene& scene);
    void UpdateTimed(Scene& scene, const std::optional<WindFrameRequest>& request);
    void UpdateThreads(const WindFrameRequest& request);
    void ClearAll(Scene& scene);
    // Drops every group, thread and spring (no wind, or other objects moving): all slots back at rest, regrouped next frame.
    void Reset(Scene& scene);
    // Whether the wind moves objects of this profile (WindFrameRequest::organic and inorganic).
    bool Moves(MeshWindProfile profile) const noexcept;
    Matrix4 SwayOf(const Group& group, const Spring& spring) const;

    WindGustField m_gusts;
    SceneIdentity m_scene = 0;
    std::uint64_t m_structureRevision = UINT64_MAX;
    std::uint64_t m_runtimeRevision = UINT64_MAX;
    // Per slot what its grouping read (InputOf), and this frame's, and the slots that differ.
    std::vector<std::uint64_t> m_slotInputs;
    std::vector<std::uint64_t> m_nextInputs;
    std::vector<std::uint32_t> m_changed;
    std::uint64_t m_refreshes = 0;
    std::size_t m_adopted = 0;
    std::size_t m_memberCount = 0;
    std::size_t m_liveGroups = 0;
    std::size_t m_swayingGroups = 0;
    std::size_t m_heldGroups = 0;
    std::optional<View> m_view;
    float m_updateMicroseconds = 0.0f;
    std::uint64_t m_rebuilds = 0;
    float m_rebuildMicroseconds = 0.0f;
    std::uint64_t m_clockIdentity = UINT64_MAX;
    std::uint64_t m_frame = 0;
    bool m_rebuild = true;
    // What the groups were built for (WindFrameRequest::organic and inorganic); a change regroups everything.
    bool m_organic = true;
    bool m_inorganic = true;

    // Groups (by placement too), each wind object's group (UINT32_MAX: none) and what the poses read of it; the slots without
    // wind by placement (adoption candidates; per slot whether it is one), and the groups to recompute.
    std::vector<Group> m_groups;
    std::unordered_map<GroupKey, std::uint32_t, GroupKeyHash> m_groupIndex;
    std::unordered_map<GroupKey, std::vector<std::uint32_t>, GroupKeyHash> m_candidates;
    std::vector<std::uint8_t> m_slotCandidate;
    std::vector<GroupKey> m_slotCandidateKey;
    std::vector<std::uint32_t> m_dirty;
    std::vector<std::uint32_t> m_slotGroup;
    std::vector<SlotWind> m_groupWind;
    std::uint64_t m_groupRevision = 0;
    std::vector<Vector3> m_crowns;
    std::unordered_map<GroupKey, Spring, GroupKeyHash> m_springs;
    std::unordered_map<GroupKey, AirSample, GroupKeyHash> m_air;
    // Thread Set cells: per slot its index (UINT32_MAX: none), and per cell its wind, its spans' amplitudes and AIR's wind at
    // its points.
    std::vector<ThreadSlot> m_threads;
    std::vector<std::uint32_t> m_slotThread;
    std::vector<SlotWind> m_threadWind;
    std::vector<std::vector<float>> m_threadAmplitudes;
    std::vector<AirSample> m_threadAir;
    // The thread cells' AIR points (after the crowns in m_crowns).
    std::vector<Vector3> m_threadPoints;
    // The slots swayed last frame, so the ones no longer swayed lose theirs.
    std::vector<std::uint32_t> m_swayed;
    Canopy m_canopy;
    // Per group the canopy's share of the wind it felt this frame.
    std::vector<float> m_shelter;
    // Optimization sweep t3-01: each group's outcome this frame (none, held, swayed) and its sway, from the parallel step.
    std::vector<std::uint8_t> m_groupOutcomes;
    std::vector<Matrix4> m_groupSways;
    bool m_canopyDirty = true;
    std::uint64_t m_canopyFrame = 0;

    public:
    // Tests (build/wind): the tallest swaying plants' state this frame, for the smoothness trace.
    struct TraceSample
    {
        float height = 0.0f;
        float tilt[2] = {0.0f, 0.0f};
        float wind[2] = {0.0f, 0.0f};
        float strength = 0.0f;
        float trunkHertz = 0.0f;
        float rigidity = 0.0f;
        float trunkRadius = 0.0f;
        float shelter = 1.0f;
    };
    std::vector<TraceSample> SampleTallest(std::size_t count) const;
};
