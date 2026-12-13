#include "Renderer/Wind/WindSway.h"

#include "Renderer/Mesh.h"
#include "Renderer/RenderSlotView.h"
#include "assets/MeshWind.h"
#include "Scene/Scene.h"
#include "Core/JobPool.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string_view>

namespace
{
    constexpr float WindPi = 3.14159265358979f;
    // Sway steps smaller than this on screen (pixels, at the plant's top) wait until they add up to it (Update).
    constexpr float SwayStepPixels = 0.25f;
    // Springs advance in steps of at most this (seconds), so a slow frame does not blow them up.
    constexpr float SpringStep = 1.0f / 120.0f;
    // At most this many steps a frame; a longer frame (a hitch) advances the springs less than its length.
    constexpr int MaximumSpringSteps = 24;
    // How far plants lean: radians per (m/s) squared of wind at their crown, at stiffness 1, and at most.
    constexpr float FoliageLean = 0.0006f;
    constexpr float MaximumFoliageLean = 0.25f;
    // How far hanging objects swing out: the tangent of their angle per (m/s) squared, and at most (radians).
    constexpr float HangingLean = 0.004f;
    constexpr float MaximumHangingLean = 0.6f;

    // Threads sway (W9). The AIR sampler's points (WindAirSampler::MaximumPoints): crowns first, then span points.
    constexpr std::size_t MaximumAirPoints = 4096;
    // Wind read along each span (perpendicular to it), at the middles of four equal parts.
    constexpr std::uint32_t PointsPerSpan = 4;
    constexpr std::size_t SpanFloats = 16;
    // Per span this frame (WindDeform.hlsl's ThreadAmplitudes).
    constexpr std::size_t AmplitudeFloats = WindSway::ThreadAmplitudeFloats;
    // A span swings out about its chord until the wind's drag balances its weight: the tangent of that angle per (m/s)
    // squared, and at most (radians). It answers the wind of ThreadDelay seconds ago.
    constexpr float ThreadLean = 0.005f;
    constexpr float MaximumThreadSwing = 0.6f;
    constexpr float ThreadDelay = 0.35f;
    // Its oscillation about that: the first mode's amplitude per sag (or free length) at 10 m/s, and the higher modes' shares.
    constexpr float ThreadFlutter = 0.12f;
    constexpr float ModeShares[3] = {1.0f, 0.35f, 0.15f};
    // Its roll about its own centre line (a striped or flat thread turns), radians at 10 m/s, and at most.
    constexpr float ThreadRoll = 0.5f;
    constexpr float MaximumThreadRoll = 0.8f;
    // A bundle's winding about its centre line (radians at 10 m/s, and at most), slower than its swing.
    constexpr float ThreadWinding = 0.7f;
    constexpr float MaximumThreadWinding = 1.0f;

    // A plant's motion by its size and trunk (build/wind/review/part2/README.md: sources). Its trunk is a cantilever beam: under
    // the wind's drag on its crown (area times speed squared) its tip bends as load * height^2 / radius^4 (Euler-Bernoulli,
    // the angle), relative to a reference tree (10 m tall, 14 cm trunk, 6 m crown), which leans as plants did before. Without a
    // trunk in its geometry, its size estimates one (elastic similarity: radius grows as height^1.5). It swings at the measured
    // trees' frequency for its height (Habel et al.: f ~ L^-0.59; a bare beam would ignore its crown's mass), a little faster
    // for a trunk thicker than its height suggests: 40 m trees about 0.2 Hz, saplings about 1 Hz. Its branches (about 0.3 of
    // its height long) swing by the same law, and bob by their size.
    constexpr float ReferenceHeight = 10.0f;
    constexpr float AllometricRadius = 0.0022f;
    constexpr float ReferenceRadius = AllometricRadius * 31.6227766f;
    constexpr float ReferenceCrown = 0.6f * 6.0f * ReferenceHeight;
    constexpr float ReferenceHertz = 0.42f;

    WindPlantMotion PlantMotion(float height, float trunkRadius, float crownWidth, float stiffness)
    {
        WindPlantMotion motion;
        height = (std::max)(height, 0.2f);
        const float estimated = AllometricRadius * height * std::sqrt(height);
        const float radius = std::clamp(trunkRadius > 0.0f ? trunkRadius : estimated, 0.002f, 0.06f * height);
        const float crown = 0.6f * (std::max)(crownWidth, 0.05f * height) * height;
        const float relativeHeight = height / ReferenceHeight;
        const float relativeRadius = radius / ReferenceRadius;
        const float load = crown / ReferenceCrown;
        motion.rigidity = std::clamp(load * relativeHeight * relativeHeight /
            (relativeRadius * relativeRadius * relativeRadius * relativeRadius), 0.04f, 2.5f);
        const float thickness = std::clamp(std::sqrt(radius / estimated), 0.7f, 1.4f);
        motion.trunkHertz = std::clamp(ReferenceHertz * std::pow(relativeHeight, -0.59f) * thickness, 0.1f, 1.5f) *
            std::sqrt(stiffness);
        motion.branchHertz = std::clamp(0.7f * 2.55f * std::pow(0.3f * height, -0.59f), 0.35f, 2.5f) * std::sqrt(stiffness);
        // A share of its height: 1.5 percent at the reference, less for bigger plants (their branches are stiffer for their size).
        motion.branchAmplitude = 0.015f * std::pow(ReferenceHeight / height, 0.3f);
        return motion;
    }

    Vector3 TransformPoint(const Matrix4& model, const Vector3& point)
    {
        return {
            model.m[0][0] * point.x + model.m[0][1] * point.y + model.m[0][2] * point.z + model.m[0][3],
            model.m[1][0] * point.x + model.m[1][1] * point.y + model.m[1][2] * point.z + model.m[1][3],
            model.m[2][0] * point.x + model.m[2][1] * point.y + model.m[2][2] * point.z + model.m[2][3]};
    }

    // A world direction in the model's own space (through the inverse of its 3x3, for rotation and uniform scale).
    Vector3 ToObject(const Matrix4& model, const Vector3& direction)
    {
        Vector3 result{
            model.m[0][0] * direction.x + model.m[1][0] * direction.y + model.m[2][0] * direction.z,
            model.m[0][1] * direction.x + model.m[1][1] * direction.y + model.m[2][1] * direction.z,
            model.m[0][2] * direction.x + model.m[1][2] * direction.y + model.m[2][2] * direction.z};
        result.y = 0.0f;
        const float length = std::sqrt(result.x * result.x + result.z * result.z);
        return length > 1.0e-6f ? Vector3{result.x / length, 0.0f, result.z / length} : Vector3{1.0f, 0.0f, 0.0f};
    }

    // A rotation by `angle` radians about the unit `axis` through `pivot`.
    Matrix4 RotationAbout(const Vector3& pivot, const Vector3& axis, float angle)
    {
        const float c = std::cos(angle);
        const float s = std::sin(angle);
        const float t = 1.0f - c;
        Matrix4 rotation = Matrix4::Identity();
        rotation.m[0][0] = c + axis.x * axis.x * t;
        rotation.m[0][1] = axis.x * axis.y * t - axis.z * s;
        rotation.m[0][2] = axis.x * axis.z * t + axis.y * s;
        rotation.m[1][0] = axis.y * axis.x * t + axis.z * s;
        rotation.m[1][1] = c + axis.y * axis.y * t;
        rotation.m[1][2] = axis.y * axis.z * t - axis.x * s;
        rotation.m[2][0] = axis.z * axis.x * t - axis.y * s;
        rotation.m[2][1] = axis.z * axis.y * t + axis.x * s;
        rotation.m[2][2] = c + axis.z * axis.z * t;

        // p' = R (p - pivot) + pivot.
        for(int row = 0; row < 3; ++row)
        {
            const float turned = rotation.m[row][0] * pivot.x + rotation.m[row][1] * pivot.y + rotation.m[row][2] * pivot.z;
            rotation.m[row][3] = (row == 0 ? pivot.x : row == 1 ? pivot.y : pivot.z) - turned;
        }

        return rotation;
    }

    std::uint32_t Hash(std::uint32_t value)
    {
        value ^= value >> 16;
        value *= 0x7FEB352Du;
        value ^= value >> 15;
        value *= 0x846CA68Bu;
        value ^= value >> 16;
        return value;
    }

    // The same placement (rotation and scale too), to a hundredth of a millimetre.
    bool SameMatrix(const Matrix4& a, const Matrix4& b)
    {
        for(int row = 0; row < 3; ++row)
        {
            for(int column = 0; column < 4; ++column)
            {
                if(std::abs(a.m[row][column] - b.m[row][column]) > 1.0e-5f * (column == 3 ? 100.0f : 1.0f))
                {
                    return false;
                }
            }
        }

        return true;
    }

    // Plants lower than this (metres) do not sway whole (Update).
    constexpr float MinimumSwayHeight = 1.0f;

    bool Sways(MeshWindProfile profile)
    {
        return profile == MeshWindProfile::Foliage || profile == MeshWindProfile::Hanging;
    }

    Vector3 Load(const float* values)
    {
        return {values[0], values[1], values[2]};
    }

    void Store(float* values, const Vector3& vector)
    {
        values[0] = vector.x;
        values[1] = vector.y;
        values[2] = vector.z;
    }

    // A span's first mode at `t` (0 to 1 along it): a held span bows in the middle, a free tip swings from its hold.
    float FirstMode(float t, std::uint32_t flags)
    {
        if((flags & 2u) != 0u)
        {
            return t;
        }

        if((flags & 1u) != 0u)
        {
            return 1.0f - t;
        }

        return std::sin(WindPi * t);
    }

    // A world vector in the model's own space, its length still in world units (rotation and uniform scale).
    Vector3 ToObjectVector(const Matrix4& model, const Vector3& vector, float scale)
    {
        const float inverse = scale > 1.0e-6f ? 1.0f / scale : 1.0f;
        return Vector3{
            model.m[0][0] * vector.x + model.m[1][0] * vector.y + model.m[2][0] * vector.z,
            model.m[0][1] * vector.x + model.m[1][1] * vector.y + model.m[2][1] * vector.z,
            model.m[0][2] * vector.x + model.m[1][2] * vector.y + model.m[2][2] * vector.z} * inverse;
    }
}

std::size_t WindSway::GroupKeyHash::operator()(const GroupKey& key) const noexcept
{
    std::uint64_t hash = 1469598103934665603ull;

    for(const std::uint32_t value : {static_cast<std::uint32_t>(key.x), static_cast<std::uint32_t>(key.y),
        static_cast<std::uint32_t>(key.z), key.profile})
    {
        hash = (hash ^ value) * 1099511628211ull;
    }

    return static_cast<std::size_t>(hash);
}

void WindSway::ClearAll(Scene& scene)
{
    for(const std::uint32_t slot : m_swayed)
    {
        scene.SetWindSway(slot, nullptr);
    }

    m_swayed.clear();
}

WindSway::GroupKey WindSway::KeyOf(const Matrix4& model, MeshWindProfile profile)
{
    GroupKey key;
    key.x = static_cast<std::int32_t>(std::lround(model.m[0][3] * 100.0f));
    key.y = static_cast<std::int32_t>(std::lround(model.m[1][3] * 100.0f));
    key.z = static_cast<std::int32_t>(std::lround(model.m[2][3] * 100.0f));
    key.profile = static_cast<std::uint32_t>(profile);
    return key;
}

std::uint64_t WindSway::InputOf(const Scene& scene, const Mesh* mesh, std::size_t slot)
{
    // Which mesh the slot draws, whether it has wind and whether it is drawn: everything its grouping reads that changes
    // without a structure or transform change (the mesh's bounds and wind come with the mesh).
    if(!mesh)
    {
        return 0;
    }

    const std::uint64_t windy = mesh->HasWind() ? 1u : 0u;
    const std::uint64_t drawn = scene.IsSlotRendered(static_cast<RenderObjectID>(slot)) ? 2u : 0u;
    return reinterpret_cast<std::uintptr_t>(mesh) | windy | drawn;
}

void WindSway::Reset(Scene& scene)
{
    ClearAll(scene);
    m_groups.clear();
    m_groupIndex.clear();
    m_candidates.clear();
    m_slotInputs.clear();
    m_memberCount = 0;
    m_liveGroups = 0;
    m_adopted = 0;
    m_slotGroup.clear();
    m_groupWind.clear();
    m_crowns.clear();
    m_springs.clear();
    m_threads.clear();
    m_slotThread.clear();
    m_threadWind.clear();
    m_threadAmplitudes.clear();
    m_threadAir.clear();
    m_canopyDirty = true;
    m_rebuild = true;
}

bool WindSway::Moves(MeshWindProfile profile) const noexcept
{
    return profile == MeshWindProfile::Foliage ? m_organic : m_inorganic;
}

void WindSway::Classify(const Scene& scene, std::size_t slot, bool threads)
{
    const Mesh* const mesh = RenderSlotView(scene).GetMesh(slot);

    if(!mesh || !mesh->GetBounds().valid || !scene.IsSlotRendered(static_cast<RenderObjectID>(slot)))
    {
        return;
    }

    // A kind the wind does not move (Features): no wind object, drawn at rest.
    if(mesh->HasWind() && !Moves(mesh->GetWindParameters().profile))
    {
        return;
    }

    const Matrix4 model = scene.GetSlots().GetUnswayedPresentationModel(static_cast<RenderObjectID>(slot));

    // A mesh without wind may be a part of the foliage group at its placement (Recompute).
    if(!mesh->HasWind())
    {
        const GroupKey key = KeyOf(model, MeshWindProfile::Foliage);
        m_candidates[key].push_back(static_cast<std::uint32_t>(slot));
        m_slotCandidate[slot] = 1;
        m_slotCandidateKey[slot] = key;

        if(const auto group = m_groupIndex.find(key); group != m_groupIndex.end())
        {
            m_dirty.push_back(group->second);
        }

        return;
    }

    // Thread Set cells stay where they are; their spans swing (UpdateThreads).
    if(mesh->GetWindParameters().profile == MeshWindProfile::Thread)
    {
        if(threads && mesh->GetThreadWindSpans().size() >= SpanFloats)
        {
            m_slotThread[slot] = static_cast<std::uint32_t>(m_threads.size());
            m_threads.push_back({static_cast<std::uint32_t>(slot), mesh, model, 0, 0});
        }

        return;
    }

    const GroupKey key = KeyOf(model, mesh->GetWindParameters().profile);
    const auto [entry, added] = m_groupIndex.try_emplace(key, static_cast<std::uint32_t>(m_groups.size()));

    if(added)
    {
        Group group;
        group.key = key;
        group.profile = mesh->GetWindParameters().profile;
        group.model = model;
        m_groups.push_back(std::move(group));
        m_crowns.emplace_back();
        m_groupWind.emplace_back();
    }

    m_groups[entry->second].windMembers.push_back(static_cast<std::uint32_t>(slot));
    m_slotGroup[slot] = entry->second;
    m_dirty.push_back(entry->second);
}

void WindSway::Unclassify(std::size_t slot)
{
    if(m_slotCandidate[slot])
    {
        // Where it stood when it became a candidate (it may have moved since).
        const GroupKey key = m_slotCandidateKey[slot];

        if(const auto candidates = m_candidates.find(key); candidates != m_candidates.end())
        {
            std::erase(candidates->second, static_cast<std::uint32_t>(slot));
        }

        if(const auto group = m_groupIndex.find(key); group != m_groupIndex.end())
        {
            m_dirty.push_back(group->second);
        }

        m_slotCandidate[slot] = 0;
    }

    if(const std::uint32_t index = m_slotGroup[slot]; index != UINT32_MAX)
    {
        std::erase(m_groups[index].windMembers, static_cast<std::uint32_t>(slot));
        m_slotGroup[slot] = UINT32_MAX;
        m_dirty.push_back(index);
    }
}

void WindSway::Recompute(const Scene& scene, std::uint32_t index)
{
    const RenderSlotView slots(scene);
    Group& group = m_groups[index];

    // The members it had lose it; the ones it keeps take it back below.
    for(const std::uint32_t slot : group.members)
    {
        if(m_slotGroup[slot] == index)
        {
            m_slotGroup[slot] = UINT32_MAX;
        }
    }

    m_memberCount -= group.members.size();
    m_adopted -= group.adopted;
    group.spring = nullptr;
    group.fresh = true;
    m_liveGroups -= group.members.empty() ? 0 : 1;
    group.members.clear();
    group.adopted = 0;

    // A group whose meshes all left stays, empty, for its placement's return (the next full rebuild drops it).
    if(group.windMembers.empty())
    {
        return;
    }

    // In slot order, as a full rebuild lists them: its placement is its first slot's with wind (one may have moved away, or
    // in), and the last one's kind is its foliage's.
    std::sort(group.windMembers.begin(), group.windMembers.end());
    group.model = scene.GetSlots().GetUnswayedPresentationModel(static_cast<RenderObjectID>(group.windMembers.front()));
    group.stiffness = 0.0f;
    group.bend = 0.0f;
    group.foliage = MeshWindParameters{MeshWindProfile::None};
    group.minimum = Vector3{FLT_MAX, FLT_MAX, FLT_MAX};
    group.maximum = Vector3{-FLT_MAX, -FLT_MAX, -FLT_MAX};

    for(const std::uint32_t slot : group.windMembers)
    {
        const Mesh* const mesh = slots.GetMesh(slot);
        const MeshWindParameters& wind = mesh->GetWindParameters();
        const MeshBounds& bounds = mesh->GetBounds();
        group.minimum = {(std::min)(group.minimum.x, bounds.min.x), (std::min)(group.minimum.y, bounds.min.y),
            (std::min)(group.minimum.z, bounds.min.z)};
        group.maximum = {(std::max)(group.maximum.x, bounds.max.x), (std::max)(group.maximum.y, bounds.max.y),
            (std::max)(group.maximum.z, bounds.max.z)};
        // The stiffest part holds the group (a stiff trunk with soft leaves sways as stiffly as its trunk).
        group.stiffness = (std::max)(group.stiffness, wind.stiffness);
        group.bend = (std::max)(group.bend, wind.profile == MeshWindProfile::Foliage ? wind.bend : 1.0f);

        // The parts' wind, for the adopted ones: the stiffest part's stiffness and the largest strengths.
        if(group.profile == MeshWindProfile::Foliage)
        {
            const bool first = group.foliage.profile != MeshWindProfile::Foliage;
            group.foliage.profile = MeshWindProfile::Foliage;
            group.foliage.kind = wind.kind;
            group.foliage.bend = first ? wind.bend : (std::max)(group.foliage.bend, wind.bend);
            group.foliage.branches = first ? wind.branches : (std::max)(group.foliage.branches, wind.branches);
            group.foliage.flutter = first ? wind.flutter : (std::max)(group.foliage.flutter, wind.flutter);
        }

        group.members.push_back(slot);
        m_slotGroup[slot] = index;
    }

    group.foliage.stiffness = group.stiffness;

    // Split plants: a mesh without wind at a foliage group's placement, standing within its crown and not much larger (a
    // trunk or branches exported apart from the leaves), is a part of that plant. It sways with the group, and bends and
    // bobs with it (its pose reads no stream: WindDeform.hlsl), so the leaves stay on their branches.
    const auto candidates = group.profile == MeshWindProfile::Foliage ? m_candidates.find(group.key) : m_candidates.end();

    if(candidates != m_candidates.end())
    {
        const Vector3 low = group.minimum;
        const Vector3 high = group.maximum;
        const float width = (std::max)(high.x - low.x, high.z - low.z);

        for(const std::uint32_t slot : candidates->second)
        {
            const Mesh* const mesh = slots.GetMesh(slot);

            if(!mesh || !SameMatrix(group.model,
                scene.GetSlots().GetUnswayedPresentationModel(static_cast<RenderObjectID>(slot))))
            {
                continue;
            }

            const MeshBounds& bounds = mesh->GetBounds();
            const float centreX = 0.5f * (bounds.min.x + bounds.max.x);
            const float centreZ = 0.5f * (bounds.min.z + bounds.max.z);
            const bool within = centreX >= low.x && centreX <= high.x && centreZ >= low.z && centreZ <= high.z &&
                (std::max)(bounds.max.x - bounds.min.x, bounds.max.z - bounds.min.z) <= 2.0f * width &&
                bounds.max.y - bounds.min.y <= 2.0f * (std::max)(high.y - low.y, width);

            if(!within)
            {
                continue;
            }

            group.minimum = {(std::min)(group.minimum.x, bounds.min.x), (std::min)(group.minimum.y, bounds.min.y),
                (std::min)(group.minimum.z, bounds.min.z)};
            group.maximum = {(std::max)(group.maximum.x, bounds.max.x), (std::max)(group.maximum.y, bounds.max.y),
                (std::max)(group.maximum.z, bounds.max.z)};
            group.members.push_back(slot);
            m_slotGroup[slot] = index;
            ++group.adopted;
        }
    }

    m_memberCount += group.members.size();
    m_adopted += group.adopted;
    ++m_liveGroups;
    m_canopyDirty = true;

    // Foliage: the plant's true extent and its trunk, from its parts' geometry (their bounds grow by the wind's reach, so they
    // reach below the ground). The trunk is the widest one standing at the plant's bottom.
    float lowest = group.minimum.y;
    float highest = group.maximum.y;
    float trunkRadius = 0.0f;

    if(group.profile == MeshWindProfile::Foliage)
    {
        float trueLowest = FLT_MAX;
        float trueHighest = -FLT_MAX;

        for(const std::uint32_t slot : group.members)
        {
            const Mesh::WindTrunk& trunk = slots.GetMesh(slot)->GetWindTrunk();

            if(trunk.height > 0.0f)
            {
                trueLowest = (std::min)(trueLowest, trunk.bottom);
                trueHighest = (std::max)(trueHighest, trunk.bottom + trunk.height);
            }
        }

        if(trueLowest < trueHighest)
        {
            lowest = trueLowest;
            highest = trueHighest;

            for(const std::uint32_t slot : group.members)
            {
                const Mesh::WindTrunk& trunk = slots.GetMesh(slot)->GetWindTrunk();

                if(trunk.radius > 0.0f && trunk.bottom <= lowest + 0.05f * (highest - lowest))
                {
                    trunkRadius = (std::max)(trunkRadius, trunk.radius);
                }
            }
        }
    }

    const float height = highest - lowest;
    const Vector3 centre{(group.minimum.x + group.maximum.x) * 0.5f, 0.0f, (group.minimum.z + group.maximum.z) * 0.5f};
    const bool hanging = group.profile == MeshWindProfile::Hanging;
    group.pivot = TransformPoint(group.model, {centre.x, hanging ? highest : lowest, centre.z});
    group.crown = TransformPoint(group.model, {centre.x, lowest + (hanging ? 0.5f : 0.8f) * height, centre.z});
    const Vector3 top = TransformPoint(group.model, {centre.x, highest, centre.z});
    const Vector3 bottom = TransformPoint(group.model, {centre.x, lowest, centre.z});
    group.worldHeight = std::sqrt((top.x - bottom.x) * (top.x - bottom.x) + (top.y - bottom.y) * (top.y - bottom.y) +
        (top.z - bottom.z) * (top.z - bottom.z));
    m_crowns[index] = group.crown;

    // Its size in the world (the placement's scale along its height), its trunk and crown there, and how it moves.
    const float scale = height > 0.0f ? group.worldHeight / height : 1.0f;
    group.trunkRadius = trunkRadius * scale;
    group.crownWidth = (std::max)(group.maximum.x - group.minimum.x, group.maximum.z - group.minimum.z) * scale;
    group.motion = PlantMotion(group.worldHeight, group.trunkRadius, group.crownWidth, (std::max)(group.stiffness, 0.25f));

    SlotWind& wind = m_groupWind[index];
    wind.base = {centre.x, lowest, centre.z};
    wind.height = height;
    wind.motion = group.motion;
    wind.seed = static_cast<std::uint32_t>(Hash(static_cast<std::uint32_t>(group.key.x) * 73856093u ^
        static_cast<std::uint32_t>(group.key.y) * 19349663u ^ static_cast<std::uint32_t>(group.key.z) * 83492791u));
    wind.foliage = group.foliage;
    wind.group = index;
}

void WindSway::RecomputeDirty(const Scene& scene)
{
    std::sort(m_dirty.begin(), m_dirty.end());
    m_dirty.erase(std::unique(m_dirty.begin(), m_dirty.end()), m_dirty.end());

    for(const std::uint32_t index : m_dirty)
    {
        Recompute(scene, index);
    }

    m_dirty.clear();
}

bool WindSway::MatchesFullRebuild(const Scene& scene, std::string* difference) const
{
    WindSway rebuilt = *this;

    for(Group& group : rebuilt.m_groups)
    {
        group.spring = nullptr;
    }

    rebuilt.Rebuild(scene);

    const auto fail = [&](const std::string& what)
    {
        if(difference)
        {
            *difference = what;
        }

        return false;
    };

    if(rebuilt.m_liveGroups != m_liveGroups || rebuilt.m_memberCount != m_memberCount || rebuilt.m_adopted != m_adopted)
    {
        return fail("counts: groups " + std::to_string(m_liveGroups) + " vs " + std::to_string(rebuilt.m_liveGroups) +
            ", slots " + std::to_string(m_memberCount) + " vs " + std::to_string(rebuilt.m_memberCount) + ", adopted " +
            std::to_string(m_adopted) + " vs " + std::to_string(rebuilt.m_adopted));
    }

    for(const Group& expected : rebuilt.m_groups)
    {
        const auto found = m_groupIndex.find(expected.key);

        if(found == m_groupIndex.end())
        {
            return fail("a group is missing");
        }

        const Group& group = m_groups[found->second];
        std::vector<std::uint32_t> members = group.members;
        std::vector<std::uint32_t> expectedMembers = expected.members;
        std::sort(members.begin(), members.end());
        std::sort(expectedMembers.begin(), expectedMembers.end());

        if(members != expectedMembers || group.adopted != expected.adopted)
        {
            return fail("a group's members differ");
        }

        if(std::memcmp(group.model.m, expected.model.m, sizeof(group.model.m)) != 0 || group.stiffness != expected.stiffness ||
            group.bend != expected.bend || group.worldHeight != expected.worldHeight ||
            std::memcmp(&group.minimum, &expected.minimum, sizeof(Vector3)) != 0 ||
            std::memcmp(&group.maximum, &expected.maximum, sizeof(Vector3)) != 0 ||
            group.foliage.kind != expected.foliage.kind || group.foliage.bend != expected.foliage.bend ||
            group.foliage.branches != expected.foliage.branches || group.foliage.flutter != expected.foliage.flutter)
        {
            return fail("a group's placement, bounds or wind differ");
        }
    }

    return true;
}

bool WindSway::Refresh(const Scene& scene, std::span<const std::uint32_t> changed)
{
    // Thread cells and new groups past the AIR points' thread share take the full rebuild (their points follow the crowns).
    const RenderSlotView slots(scene);

    for(const std::uint32_t slot : changed)
    {
        const Mesh* const mesh = slots.GetMesh(slot);

        if(m_slotThread[slot] != UINT32_MAX || (mesh && mesh->HasWind() &&
            mesh->GetWindParameters().profile == MeshWindProfile::Thread))
        {
            return false;
        }
    }

    const std::size_t groups = m_groups.size();

    for(const std::uint32_t slot : changed)
    {
        Unclassify(slot);
        Classify(scene, slot, false);
    }

    // Thread points follow the crowns; and groups left empty (a plant that moved on, or streamed out) are dropped by a full
    // rebuild once they outnumber half the live ones.
    if((!m_threads.empty() && m_groups.size() != groups) || m_groups.size() - m_liveGroups > m_liveGroups / 2 + 256)
    {
        return false;
    }

    RecomputeDirty(scene);
    m_crowns.resize(m_groups.size());
    m_crowns.insert(m_crowns.end(), m_threadPoints.begin(), m_threadPoints.end());
    ++m_groupRevision;
    return true;
}

void WindSway::Rebuild(const Scene& scene)
{
    const RenderSlotView slots(scene);
    m_groups.clear();
    m_groupIndex.clear();
    m_candidates.clear();
    m_crowns.clear();
    m_groupWind.clear();
    m_dirty.clear();
    m_threads.clear();
    m_threadAir.clear();
    m_threadPoints.clear();
    m_memberCount = 0;
    m_adopted = 0;
    m_liveGroups = 0;
    m_slotGroup.assign(slots.Count(), UINT32_MAX);
    m_slotThread.assign(slots.Count(), UINT32_MAX);
    m_slotCandidate.assign(slots.Count(), 0);
    m_slotCandidateKey.assign(slots.Count(), GroupKey{});

    for(std::size_t slot = 0; slot < slots.Count(); ++slot)
    {
        Classify(scene, slot, true);
    }

    m_dirty.clear();

    for(std::uint32_t index = 0; index < m_groups.size(); ++index)
    {
        Recompute(scene, index);
    }

    // The thread cells' span points, after the crowns, as many as the sampler takes.
    std::uint32_t threadPoints = 0;

    for(ThreadSlot& thread : m_threads)
    {
        const std::vector<float>& spans = thread.mesh->GetThreadWindSpans();
        const std::size_t count = spans.size() / SpanFloats;
        thread.firstPoint = threadPoints;

        for(std::size_t span = 0; span < count && m_crowns.size() < MaximumAirPoints; ++span)
        {
            const float* record = &spans[span * SpanFloats];
            const Vector3 start = Load(record);
            const Vector3 end = Load(record + 4);
            const Vector3 hang = Load(record + 8);

            for(std::uint32_t point = 0; point < PointsPerSpan && m_crowns.size() < MaximumAirPoints; ++point)
            {
                const float t = (static_cast<float>(point) + 0.5f) / static_cast<float>(PointsPerSpan);
                const Vector3 local = start + (end - start) * t + hang * (record[11] * 4.0f * t * (1.0f - t));
                m_crowns.push_back(TransformPoint(thread.model, local));
                ++thread.points;
            }
        }

        threadPoints += thread.points;
    }

    m_threadPoints.assign(m_crowns.begin() + static_cast<std::ptrdiff_t>(m_groups.size()), m_crowns.end());

    m_threadWind.assign(m_threads.size(), SlotWind{});
    m_threadAmplitudes.assign(m_threads.size(), {});

    ++m_groupRevision;
}

void WindSway::SetAirSamples(std::uint64_t groupRevision, const std::vector<AirSample>& samples)
{
    if(groupRevision != m_groupRevision || samples.size() != m_crowns.size())
    {
        return;
    }

    for(std::size_t index = 0; index < m_groups.size(); ++index)
    {
        m_air[m_groups[index].key] = samples[index];
    }

    m_threadAir.assign(samples.begin() + static_cast<std::ptrdiff_t>(m_groups.size()), samples.end());
}

const WindSway::SlotWind* WindSway::Find(std::size_t slot) const
{
    if(slot < m_slotThread.size() && m_slotThread[slot] != UINT32_MAX && m_slotThread[slot] < m_threadWind.size())
    {
        return &m_threadWind[m_slotThread[slot]];
    }

    if(slot >= m_slotGroup.size() || m_slotGroup[slot] == UINT32_MAX)
    {
        return nullptr;
    }

    return &m_groupWind[m_slotGroup[slot]];
}

std::span<const float> WindSway::FindThreadAmplitudes(std::size_t slot) const
{
    if(slot >= m_slotThread.size() || m_slotThread[slot] == UINT32_MAX || m_slotThread[slot] >= m_threadAmplitudes.size())
    {
        return {};
    }

    return m_threadAmplitudes[m_slotThread[slot]];
}

void WindSway::UpdateThreads(const WindFrameRequest& request)
{
    WindFrameRequest delayed = request;
    delayed.seconds = request.seconds - ThreadDelay;
    const float time = static_cast<float>(std::fmod(request.seconds, 3600.0));

    for(std::size_t index = 0; index < m_threads.size(); ++index)
    {
        const ThreadSlot& thread = m_threads[index];
        const std::vector<float>& spans = thread.mesh->GetThreadWindSpans();
        const std::size_t count = spans.size() / SpanFloats;
        std::vector<float>& amplitudes = m_threadAmplitudes[index];
        amplitudes.assign(count * AmplitudeFloats, 0.0f);
        const Matrix4& model = thread.model;
        const float scale = std::sqrt(model.m[0][0] * model.m[0][0] + model.m[1][0] * model.m[1][0] + model.m[2][0] * model.m[2][0]);
        float movement = 0.0f;

        for(std::size_t span = 0; span < count; ++span)
        {
            const float* record = &spans[span * SpanFloats];
            float* out = &amplitudes[span * AmplitudeFloats];
            const Vector3 start = Load(record);
            const Vector3 end = Load(record + 4);
            const Vector3 hang = Load(record + 8);
            const float amount = record[3];
            const float phase = record[7];
            const float sag = record[11];
            const Vector3 bundleOffset = Load(record + 13);
            std::uint32_t flags = 0;
            std::memcpy(&flags, &record[12], sizeof(flags));
            std::memcpy(&out[7], &flags, sizeof(flags));
            const Vector3 chord = end - start;
            const float length = chord.Length();
            const Vector3 axis = length > 1.0e-6f ? chord * (1.0f / length) : Vector3{1.0f, 0.0f, 0.0f};
            Store(&out[12], axis);

            if(!(amount > 0.0f))
            {
                continue;
            }

            // The wind across the span (its own space, m/s): the drag (speed squared, weighted by the first mode) of a moment
            // ago, which the swing follows, and the mean speed now, which drives the oscillation.
            Vector3 drag{0.0f, 0.0f, 0.0f};
            float weights = 0.0f;
            float speed = 0.0f;

            for(std::uint32_t point = 0; point < PointsPerSpan; ++point)
            {
                const float t = (static_cast<float>(point) + 0.5f) / static_cast<float>(PointsPerSpan);
                const Vector3 local = start + chord * t + hang * (sag * 4.0f * t * (1.0f - t));
                const Vector3 world = TransformPoint(model, local);
                Vector3 base = request.ambientVelocity;
                const std::size_t sample = static_cast<std::size_t>(thread.firstPoint) + span * PointsPerSpan + point;

                if(span * PointsPerSpan + point < thread.points && sample < m_threadAir.size() && m_threadAir[sample].weight > 0.0f)
                {
                    const float weight = (std::min)(m_threadAir[sample].weight, 1.0f);
                    base = base * (1.0f - weight) + m_threadAir[sample].velocity * weight;
                }

                const Vector3 before = ToObjectVector(model, m_gusts.Apply(delayed, world, base), scale);
                const Vector3 now = ToObjectVector(model, m_gusts.Apply(request, world, base), scale);
                const Vector3 across = before - axis * Vector3::Dot(before, axis);
                const Vector3 acrossNow = now - axis * Vector3::Dot(now, axis);
                const float weight = FirstMode(t, flags);
                drag = drag + across * (across.Length() * weight);
                weights += weight;
                speed += acrossNow.Length() / static_cast<float>(PointsPerSpan);
            }

            drag = drag * (weights > 0.0f ? 1.0f / weights : 0.0f);

            // The swing: about the chord, the sag turning from hanging down towards the wind; a free tip about its hold.
            const bool free = (flags & 3u) != 0u;
            const Vector3 push = free ? drag : drag - hang * Vector3::Dot(drag, hang);
            const float pushLength = push.Length();
            const float angle = (std::min)(std::atan(ThreadLean * pushLength), MaximumThreadSwing);
            Vector3 modes[3];

            if(pushLength > 1.0e-6f)
            {
                const Vector3 direction = push * (1.0f / pushLength);

                if(free)
                {
                    const Vector3 away = (flags & 2u) != 0u ? axis : axis * -1.0f;
                    modes[0] = (direction * std::sin(angle) + away * (std::cos(angle) - 1.0f)) * (0.6f * length * amount);
                }
                else
                {
                    modes[0] = (direction * std::sin(angle) + hang * (std::cos(angle) - 1.0f)) * (sag * amount);
                }
            }

            // The oscillation about it, each mode at its own frequency (a pendulum of the sag, or of half the free length).
            const Vector3 side = Vector3::Cross(axis, hang).Normalized();
            const float size = free ? 0.3f * length : sag;
            const float pendulum = free ? 0.5f * length : 0.8f * sag;
            const float first = std::clamp(std::sqrt(9.81f / (std::max)(pendulum, 0.02f)) / (2.0f * WindPi), 0.25f, 3.0f);
            const float strength = (std::min)(speed / 10.0f, 2.0f);
            const float amplitude = ThreadFlutter * amount * size * strength;

            for(int mode = 0; mode < 3; ++mode)
            {
                const float omega = 2.0f * WindPi * first * static_cast<float>(mode + 1);
                const float across = 0.6f * std::sin(omega * time + phase + 1.7f * static_cast<float>(mode + 1));
                const float along = 0.25f * std::sin(1.13f * omega * time + 1.3f * phase + static_cast<float>(mode + 1));
                modes[mode] = modes[mode] + (side * across + hang * along) * (amplitude * ModeShares[mode]);
            }

            // Within the span's reach (MeshWind::ThreadSpanReach, which the mesh's bounds allow for).
            const float total = modes[0].Length() + modes[1].Length() + modes[2].Length();
            const float limit = MeshWind::ThreadSpanReach(record) - amount * bundleOffset.Length();
            const float fit = total > limit && total > 0.0f ? limit / total : 1.0f;

            for(int mode = 0; mode < 3; ++mode)
            {
                Store(&out[mode * 4], modes[mode] * fit);
            }

            out[3] = std::clamp(ThreadRoll * amount * strength * std::sin(2.0f * WindPi * 1.3f * time + 2.1f * phase),
                -MaximumThreadRoll, MaximumThreadRoll);
            // A bundle winds about its centre line, every strand alike (their phases follow the place), slowly and back.
            const float winding = std::clamp(ThreadWinding * amount * strength *
                std::sin(2.0f * WindPi * 0.45f * first * time + phase), -MaximumThreadWinding, MaximumThreadWinding);
            Store(&out[16], bundleOffset);
            out[19] = winding;
            movement = (std::max)(movement, total * fit + std::abs(winding) * bundleOffset.Length());
        }

        m_threadWind[index].strength = movement;
    }
}

Matrix4 WindSway::SwayOf(const Group& group, const Spring& spring) const
{
    const float angle = std::sqrt(spring.tilt[0] * spring.tilt[0] + spring.tilt[1] * spring.tilt[1]);

    if(!(angle > 1.0e-7f))
    {
        return Matrix4::Identity();
    }

    // The top leans along the tilt: about up x tilt. A hanging object's bottom swings along it: the other way round.
    const float sign = group.profile == MeshWindProfile::Hanging ? -1.0f : 1.0f;
    const Vector3 axis{sign * spring.tilt[1] / angle, 0.0f, -sign * spring.tilt[0] / angle};
    return RotationAbout(group.pivot, axis, angle);
}

void WindSway::RebuildCanopy()
{
    // The tall plants (4 m and up): trees, whose crowns make a canopy. Their extent, in cells of 4 m (or larger, so the map
    // stays within 512 cells a side).
    m_canopy.top.clear();
    m_canopy.cover.clear();
    m_canopy.width = 0;
    m_canopy.depth = 0;
    float lowX = FLT_MAX;
    float lowZ = FLT_MAX;
    float highX = -FLT_MAX;
    float highZ = -FLT_MAX;

    const auto tall = [](const Group& group)
    {
        return !group.members.empty() && group.profile == MeshWindProfile::Foliage && group.worldHeight >= 4.0f;
    };

    for(const Group& group : m_groups)
    {
        if(tall(group))
        {
            const float radius = 0.5f * group.crownWidth;
            lowX = (std::min)(lowX, group.crown.x - radius);
            lowZ = (std::min)(lowZ, group.crown.z - radius);
            highX = (std::max)(highX, group.crown.x + radius);
            highZ = (std::max)(highZ, group.crown.z + radius);
        }
    }

    if(!(lowX < highX) || !(lowZ < highZ))
    {
        return;
    }

    constexpr std::uint32_t MaximumCells = 512;
    m_canopy.cellSize = (std::max)(4.0f, (std::max)(highX - lowX, highZ - lowZ) / static_cast<float>(MaximumCells - 2));
    m_canopy.originX = lowX - m_canopy.cellSize;
    m_canopy.originZ = lowZ - m_canopy.cellSize;
    m_canopy.width = (std::min)(static_cast<std::uint32_t>((highX - lowX) / m_canopy.cellSize) + 3, MaximumCells);
    m_canopy.depth = (std::min)(static_cast<std::uint32_t>((highZ - lowZ) / m_canopy.cellSize) + 3, MaximumCells);
    m_canopy.top.assign(std::size_t{m_canopy.width} * m_canopy.depth, -FLT_MAX);
    m_canopy.cover.assign(std::size_t{m_canopy.width} * m_canopy.depth, 0.0f);
    const float cellArea = m_canopy.cellSize * m_canopy.cellSize;

    // Each crown (a disc of its width) covers the cells whose centres it holds, its area shared among them.
    for(const Group& group : m_groups)
    {
        if(!tall(group))
        {
            continue;
        }

        const float radius = (std::max)(0.5f * group.crownWidth, 0.5f);
        const float x = (group.crown.x - m_canopy.originX) / m_canopy.cellSize;
        const float z = (group.crown.z - m_canopy.originZ) / m_canopy.cellSize;
        const float reach = radius / m_canopy.cellSize;
        const auto first = [](float value) { return static_cast<std::int32_t>(std::floor(value)); };
        const std::int32_t x0 = (std::max)(first(x - reach), 0);
        const std::int32_t x1 = (std::min)(first(x + reach), static_cast<std::int32_t>(m_canopy.width) - 1);
        const std::int32_t z0 = (std::max)(first(z - reach), 0);
        const std::int32_t z1 = (std::min)(first(z + reach), static_cast<std::int32_t>(m_canopy.depth) - 1);
        std::uint32_t inside = 0;

        for(int pass = 0; pass < 2; ++pass)
        {
            const float share = pass == 1 ? (std::min)(WindPi * radius * radius / (static_cast<float>((std::max)(inside, 1u)) *
                cellArea), 1.0f) : 0.0f;
            const std::int32_t centreX = std::clamp(first(x), 0, static_cast<std::int32_t>(m_canopy.width) - 1);
            const std::int32_t centreZ = std::clamp(first(z), 0, static_cast<std::int32_t>(m_canopy.depth) - 1);

            for(std::int32_t cellZ = z0; cellZ <= z1; ++cellZ)
            {
                for(std::int32_t cellX = x0; cellX <= x1; ++cellX)
                {
                    const float dx = static_cast<float>(cellX) + 0.5f - x;
                    const float dz = static_cast<float>(cellZ) + 0.5f - z;
                    const bool holds = dx * dx + dz * dz <= reach * reach || (cellX == centreX && cellZ == centreZ);

                    if(!holds)
                    {
                        continue;
                    }

                    if(pass == 0)
                    {
                        ++inside;
                        continue;
                    }

                    const std::size_t cell = static_cast<std::size_t>(cellZ) * m_canopy.width + static_cast<std::size_t>(cellX);
                    m_canopy.cover[cell] = (std::min)(m_canopy.cover[cell] + share, 1.0f);
                    m_canopy.top[cell] = (std::max)(m_canopy.top[cell], group.pivot.y + group.worldHeight);
                }
            }
        }
    }
}

float WindSway::ShelterOf(const Vector3& base, float top, float strength) const
{
    if(m_canopy.width == 0)
    {
        return 1.0f;
    }

    // Bilinear between cell centres, so a plant walking out of the wood (or the map changing) changes its wind gradually.
    const float x = (base.x - m_canopy.originX) / m_canopy.cellSize - 0.5f;
    const float z = (base.z - m_canopy.originZ) / m_canopy.cellSize - 0.5f;

    if(x < 0.0f || z < 0.0f || x >= static_cast<float>(m_canopy.width - 1) || z >= static_cast<float>(m_canopy.depth - 1))
    {
        return 1.0f;
    }

    const auto x0 = static_cast<std::uint32_t>(x);
    const auto z0 = static_cast<std::uint32_t>(z);
    const float fx = x - static_cast<float>(x0);
    const float fz = z - static_cast<float>(z0);
    float cover = 0.0f;
    float canopyTop = -FLT_MAX;

    for(std::uint32_t corner = 0; corner < 4; ++corner)
    {
        const std::uint32_t cellX = x0 + (corner & 1u);
        const std::uint32_t cellZ = z0 + (corner >> 1u);
        const float weight = ((corner & 1u) ? fx : 1.0f - fx) * ((corner >> 1u) ? fz : 1.0f - fz);
        const std::size_t cell = std::size_t{cellZ} * m_canopy.width + cellX;
        cover += weight * m_canopy.cover[cell];
        canopyTop = (std::max)(canopyTop, m_canopy.top[cell]);
    }

    // Cionco's canopy profile: u(z) = u(h) exp(a (z / h - 1)) below the canopy's top h, a about 2.5 in a dense forest and
    // less where the crowns cover less of the ground. The plant feels it at its top (a canopy tree's top is in the open).
    const float canopyHeight = canopyTop - base.y;
    const float plantHeight = top - base.y;

    if(!(cover > 0.0f) || !(canopyHeight > plantHeight) || !(canopyHeight > 0.0f))
    {
        return 1.0f;
    }

    const float attenuation = 2.5f * strength * cover;
    return std::exp(attenuation * ((std::max)(plantHeight, 0.0f) / canopyHeight - 1.0f));
}

std::vector<WindSway::TraceSample> WindSway::SampleTallest(std::size_t count) const
{
    std::vector<std::uint32_t> order;

    for(std::uint32_t index = 0; index < m_groups.size(); ++index)
    {
        const Group& group = m_groups[index];

        if(!group.members.empty() && group.spring && group.profile == MeshWindProfile::Foliage && group.worldHeight >= 1.0f)
        {
            order.push_back(index);
        }
    }

    // The tallest, and spread over the sizes: every (n / count)th of them by height.
    std::sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b)
    {
        return m_groups[a].worldHeight != m_groups[b].worldHeight ? m_groups[a].worldHeight > m_groups[b].worldHeight : a < b;
    });

    std::vector<TraceSample> samples;

    for(std::size_t pick = 0; pick < count && !order.empty(); ++pick)
    {
        const std::size_t position = (std::min)(pick * order.size() / count, order.size() - 1);
        const Group& group = m_groups[order[position]];
        const Spring& spring = *group.spring;
        TraceSample sample;
        sample.height = group.worldHeight;
        sample.tilt[0] = spring.tilt[0];
        sample.tilt[1] = spring.tilt[1];
        sample.wind[0] = spring.wind[0];
        sample.wind[1] = spring.wind[1];
        sample.strength = m_groupWind[order[position]].strength;
        sample.trunkHertz = group.motion.trunkHertz;
        sample.rigidity = group.motion.rigidity;
        sample.trunkRadius = group.trunkRadius;
        sample.shelter = order[position] < m_shelter.size() ? m_shelter[order[position]] : 1.0f;
        samples.push_back(sample);
    }

    return samples;
}

namespace
{
    // Optimization sweep t3-01: ENGINE_WIND_PARALLEL=0 steps the groups on the calling thread only.
    bool ParallelWindEnabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_WIND_PARALLEL");
            return !value || std::string_view(value) != "0";
        }();
        return enabled;
    }
}

void WindSway::Update(Scene& scene, const std::optional<WindFrameRequest>& request)
{
    const auto started = std::chrono::steady_clock::now();
    UpdateTimed(scene, request);
    m_updateMicroseconds = std::chrono::duration<float, std::micro>(std::chrono::steady_clock::now() - started).count();
}

void WindSway::UpdateTimed(Scene& scene, const std::optional<WindFrameRequest>& request)
{
    ++m_frame;

    if(!request)
    {
        Reset(scene);
        return;
    }

    // Other objects move (Project Settings, Features): everything back at rest, then regrouped for the new choice.
    if(request->organic != m_organic || request->inorganic != m_inorganic)
    {
        Reset(scene);
        m_organic = request->organic;
        m_inorganic = request->inorganic;
    }

    m_gusts.Configure(request->seed);

    // What the groups are built from, per slot (InputOf). A streaming scene changes some slots' meshes nearly every frame
    // (DenseForest: 128-256 a frame, as residency loads and releases them); those slots are regrouped alone (Refresh), as
    // regrouping 30,000 plants each time cost about 5 ms of CPU a frame. Structure, transform and scene changes regroup all.
    const RenderSlotView view(scene);
    m_nextInputs.resize(view.Count());

    // t3-01: read-only per slot, so it runs in parallel too.
    const auto readInputs = [&](std::size_t begin, std::size_t end)
    {
        for(std::size_t slot = begin; slot < end; ++slot)
        {
            m_nextInputs[slot] = InputOf(scene, view.GetMesh(slot), slot);
        }
    };

    if(ParallelWindEnabled() && view.Count() >= 8192)
    {
        JobPool::Pool::Shared().ParallelFor(view.Count(), 4096, readInputs);
    }
    else
    {
        readInputs(0, view.Count());
    }

    // Moved slots regroup alone too (a moving plant joins the group where it now stands), unless most of the scene moved.
    const auto& moved = scene.GetChangedTransforms();

    if(m_scene != scene.GetIdentity() || m_structureRevision != scene.GetStructureRevision() ||
        m_runtimeRevision != scene.GetRuntimeSlotRevision() || m_slotInputs.size() != m_nextInputs.size() ||
        moved.size() > m_nextInputs.size() / 4)
    {
        m_runtimeRevision = scene.GetRuntimeSlotRevision();
        m_rebuild = true;
    }
    else if(!m_rebuild)
    {
        m_changed.clear();

        for(std::size_t slot = 0; slot < m_nextInputs.size(); ++slot)
        {
            if(m_nextInputs[slot] != m_slotInputs[slot])
            {
                m_changed.push_back(static_cast<std::uint32_t>(slot));
            }
        }

        if(!moved.empty())
        {
            for(const RenderObjectID slot : moved)
            {
                if(slot < m_nextInputs.size())
                {
                    m_changed.push_back(static_cast<std::uint32_t>(slot));
                }
            }

            std::sort(m_changed.begin(), m_changed.end());
            m_changed.erase(std::unique(m_changed.begin(), m_changed.end()), m_changed.end());
        }

        if(!m_changed.empty())
        {
            m_rebuild = !Refresh(scene, m_changed);
            m_refreshes += m_rebuild ? 0 : 1;
        }
    }

    m_slotInputs.swap(m_nextInputs);

    // A restarted clock starts every spring from rest.
    if(m_clockIdentity != request->clockIdentity)
    {
        m_clockIdentity = request->clockIdentity;

        for(Group& group : m_groups)
        {
            group.spring = nullptr;
        }

        m_springs.clear();
        m_air.clear();
    }

    if(m_rebuild)
    {
        if(m_scene != scene.GetIdentity())
        {
            m_swayed.clear();
            m_springs.clear();
            m_air.clear();
        }

        m_scene = scene.GetIdentity();
        m_structureRevision = scene.GetStructureRevision();
        const auto rebuildStarted = std::chrono::steady_clock::now();
        Rebuild(scene);
        m_rebuildMicroseconds = std::chrono::duration<float, std::micro>(std::chrono::steady_clock::now() - rebuildStarted).count();
        ++m_rebuilds;
        m_rebuild = false;
    }

    const float delta = (std::max)(request->deltaSeconds, 0.0f);
    const int steps = delta > 0.0f ? (std::min)(static_cast<int>(std::ceil(delta / SpringStep)), MaximumSpringSteps) : 0;
    const float step = steps > 0 ? (std::min)(delta / static_cast<float>(steps), SpringStep) : 0.0f;
    std::vector<std::uint32_t> swayed;
    swayed.reserve(m_memberCount);
    m_swayingGroups = 0;
    m_heldGroups = 0;

    // The canopy follows the plants, at most twice a second while they change (streaming regroups every few frames).
    if(m_canopyDirty && m_frame >= m_canopyFrame + 30)
    {
        RebuildCanopy();
        m_canopyDirty = false;
        m_canopyFrame = m_frame;
    }

    m_shelter.assign(m_groups.size(), 1.0f);

    // Low plants (grass, ferns, small weeds: below MinimumSwayHeight) bend in their poses only: swaying each of thousands
    // of clumps whole moves thousands of instances every frame, which cost the Foliage meadow 19 ms (Debug) against 2.3
    // ms without; their poses' bending reads the same at their size. ENGINE_WIND_SWAY_MINIMUM=<metres> sets the height
    // (0 sways every plant).
    static const float swayMinimum = []
    {
        const char* setting = std::getenv("ENGINE_WIND_SWAY_MINIMUM");
        return setting ? (std::max)(static_cast<float>(std::atof(setting)), 0.0f) : MinimumSwayHeight;
    }();

    // Optimization sweep t3-01: each group's spring step is independent of every other group's (its own spring, shelter and
    // wind slots), so the groups step in parallel on the job pool and their sways are applied to the scene afterwards, in group
    // order, as before. The springs are found first, serially (the map grows), and the gust field's per-frame drift is primed
    // once (its only mutable state), so the parallel part only reads shared state. Same arithmetic per group: same result.
    enum class GroupOutcome : std::uint8_t { None, Held, Swayed };
    m_groupOutcomes.assign(m_groups.size(), std::uint8_t{0});
    m_groupSways.resize(m_groups.size());
    bool sharedSpring = false;

    for(Group& group : m_groups)
    {
        if(group.members.empty())
        {
            continue;
        }

        // Its spring, found once (the map's elements stay where they are while it grows).
        if(!group.spring)
        {
            group.spring = &m_springs[group.key];
        }

        // Two groups on one spring would step it in order: keep the serial loop then.
        sharedSpring = sharedSpring || group.spring->lastFrame == m_frame;
        group.spring->lastFrame = m_frame;
    }

    (void)m_gusts.Apply(*request, Vector3{0.0f, 0.0f, 0.0f}, request->ambientVelocity);

    const auto stepGroup = [&](std::size_t index) -> GroupOutcome
    {
        Group& group = m_groups[index];

        if(group.members.empty())
        {
            return GroupOutcome::None;
        }

        Spring& spring = *group.spring;

        // The wind at the crown: AIR's where it reaches, else the ambient wind, with the gusts.
        Vector3 base = request->ambientVelocity;

        if(const auto air = m_air.empty() ? m_air.end() : m_air.find(group.key); air != m_air.end() && air->second.weight > 0.0f)
        {
            const float weight = (std::min)(air->second.weight, 1.0f);
            base = base * (1.0f - weight) + air->second.velocity * weight;
        }

        Vector3 gusty = m_gusts.Apply(*request, group.crown, base);
        const bool hanging = group.profile == MeshWindProfile::Hanging;
        const float stiffness = (std::max)(group.stiffness, 0.25f);

        // Below a forest's canopy the wind is weaker (foliage only: signs and awnings stand in streets).
        if(group.profile == MeshWindProfile::Foliage && request->canopyShelter > 0.0f)
        {
            const float shelter = ShelterOf(group.pivot, group.pivot.y + group.worldHeight, request->canopyShelter);
            m_shelter[index] = shelter;
            gusty = gusty * shelter;
        }

        // What the plant feels: a low-pass near its own sway frequency (a time constant of 1.5 periods' radian, from a quarter
        // of a second for a sapling to a second and a half for a tall tree), so gusts push it smoothly. Hanging objects and
        // cloth follow the wind as before (their springs and ripples smooth it).
        if(!spring.windSet)
        {
            spring.wind[0] = gusty.x;
            spring.wind[1] = gusty.z;
            spring.windSet = true;
        }
        else if(group.profile == MeshWindProfile::Foliage && delta > 0.0f)
        {
            const float constant = std::clamp(1.5f / (2.0f * WindPi * group.motion.trunkHertz), 0.25f, 1.5f);
            const float follow = 1.0f - std::exp(-delta / constant);
            spring.wind[0] += (gusty.x - spring.wind[0]) * follow;
            spring.wind[1] += (gusty.z - spring.wind[1]) * follow;
        }
        else if(group.profile != MeshWindProfile::Foliage)
        {
            spring.wind[0] = gusty.x;
            spring.wind[1] = gusty.z;
        }

        const Vector3 wind{spring.wind[0], gusty.y, spring.wind[1]};
        const float speed = std::sqrt(wind.x * wind.x + wind.z * wind.z);

        SlotWind& slotWind = m_groupWind[index];
        slotWind.strength = (std::min)(speed / 10.0f, 2.0f) / stiffness;
        slotWind.direction = ToObject(group.model, {speed > 1.0e-4f ? wind.x : 1.0f, 0.0f, speed > 1.0e-4f ? wind.z : 0.0f});

        if(!Sways(group.profile) || (group.profile == MeshWindProfile::Foliage && group.worldHeight < swayMinimum))
        {
            return GroupOutcome::None;
        }

        // The lean the wind holds it at, along the wind.
        float target[2] = {0.0f, 0.0f};

        if(speed > 1.0e-4f)
        {
            // Foliage leans by its trunk (PlantMotion's rigidity: a thick old conifer hardly at all).
            const float lean = hanging ? std::atan(HangingLean * speed * speed / stiffness) :
                (std::min)(FoliageLean * group.bend * group.motion.rigidity * speed * speed / stiffness, MaximumFoliageLean);
            const float limited = (std::min)(lean, hanging ? MaximumHangingLean : MaximumFoliageLean);
            target[0] = wind.x / speed * limited;
            target[1] = wind.z / speed * limited;
        }

        // Plants swing at their trunk's frequency (PlantMotion); hanging objects as a pendulum, sqrt(g / L), their length about
        // half the object. Trees are a little underdamped (their leaves' drag).
        const float height = (std::max)(group.worldHeight, 0.2f);
        const float frequency = hanging ? std::sqrt(9.81f / (0.5f * height)) / (2.0f * WindPi) : group.motion.trunkHertz;
        const float omega = 2.0f * WindPi * frequency;
        const float damping = hanging ? 0.06f : 0.18f;

        for(int iteration = 0; iteration < steps; ++iteration)
        {
            for(int axis = 0; axis < 2; ++axis)
            {
                const float acceleration = omega * omega * (target[axis] - spring.tilt[axis]) -
                    2.0f * damping * omega * spring.velocity[axis];
                spring.velocity[axis] += acceleration * step;
                spring.tilt[axis] += spring.velocity[axis] * step;
            }
        }

        // A step its top would move less than SwayStepPixels on screen waits until the steps add up to that: far plants change
        // their transforms only every few frames (each moved instance costs every transform reader), never more than that
        // fraction of a pixel behind.
        if(!group.fresh && spring.applied && m_view)
        {
            const float tilt[2] = {spring.tilt[0] - spring.appliedTilt[0], spring.tilt[1] - spring.appliedTilt[1]};
            const float moved = std::sqrt(tilt[0] * tilt[0] + tilt[1] * tilt[1]) * group.worldHeight;
            const Vector3 offset = group.crown - m_view->position;
            const float distance = (std::max)(std::sqrt(offset.x * offset.x + offset.y * offset.y + offset.z * offset.z) -
                group.worldHeight, m_view->nearPlane);

            if(moved * m_view->pixelsAtUnitDistance < SwayStepPixels * distance)
            {
                return GroupOutcome::Held;
            }
        }

        group.fresh = false;
        spring.applied = true;
        spring.appliedTilt[0] = spring.tilt[0];
        spring.appliedTilt[1] = spring.tilt[1];
        m_groupSways[index] = SwayOf(group, spring);
        return GroupOutcome::Swayed;
    };

    const auto stepRange = [&](std::size_t begin, std::size_t end)
    {
        for(std::size_t index = begin; index < end; ++index)
        {
            m_groupOutcomes[index] = static_cast<std::uint8_t>(stepGroup(index));
        }
    };

    if(sharedSpring || !ParallelWindEnabled() || m_groups.size() < 256)
    {
        stepRange(0, m_groups.size());
    }
    else
    {
        JobPool::Pool::Shared().ParallelFor(m_groups.size(), 256, stepRange);
    }

    for(std::size_t index = 0; index < m_groups.size(); ++index)
    {
        const Group& group = m_groups[index];

        switch(static_cast<GroupOutcome>(m_groupOutcomes[index]))
        {
        case GroupOutcome::Held:
            swayed.insert(swayed.end(), group.members.begin(), group.members.end());
            ++m_heldGroups;
            break;
        case GroupOutcome::Swayed:
            ++m_swayingGroups;

            for(const std::uint32_t slot : group.members)
            {
                scene.SetWindSway(slot, &m_groupSways[index]);
                swayed.push_back(slot);
            }
            break;
        case GroupOutcome::None:
            break;
        }
    }

    // Slots that left (another mesh, removed, hidden, no longer a wind object) lose their sway.
    std::sort(swayed.begin(), swayed.end());

    for(const std::uint32_t slot : m_swayed)
    {
        if(!std::binary_search(swayed.begin(), swayed.end(), slot))
        {
            scene.SetWindSway(slot, nullptr);
        }
    }

    m_swayed = std::move(swayed);
    UpdateThreads(*request);

    // Springs of groups that are gone (moved, removed) are dropped after a while.
    if((m_frame & 255u) == 0u)
    {
        std::erase_if(m_springs, [&](const auto& entry) { return entry.second.lastFrame + 600 < m_frame; });
    }
}
