#pragma once

#include "Math/Vector3.h"
#include "Renderer/Decals/DecalGpuTypes.h"
#include "Renderer/Decals/DecalScene.h"

#include <cstdint>
#include <span>
#include <vector>

// An emissive decal as a light (DecalLightSelection below chooses them). Decal lights follow the mesh lights in the
// same buffer, light table and constant, so every light sampler, MIS weight and RTXDI path takes them as mesh lights; only
// PathTraceSampleMeshLight tells them apart, by the marker (PathTraceSampleDecalLight). Their record, in place of a mesh light's
// (64 bytes): the quad's centre, half its X extent and half its Y extent (Y negated, and the half depth negative, when that
// makes cross(X, Y) point the way the decal projects from), each with one component of the emission factor (nits: material
// emission x emission opacity x decal opacity), then the marker, the emission texture, the signed half depth of the box and
// the colour texture (bindless indices, 0xFFFFFFFF for none). No CDF: the quad is sampled uniformly.
struct DecalLightRecord
{
    float centre[3] = {};
    float emissionRed = 0.0f;
    float halfX[3] = {};
    float emissionGreen = 0.0f;
    float halfY[3] = {};
    float emissionBlue = 0.0f;
    std::uint32_t marker = 0xFFFFFFFFu;
    std::uint32_t emissionTexture = 0xFFFFFFFFu;
    float signedHalfDepth = 0.0f;
    std::uint32_t colorTexture = 0xFFFFFFFFu;
};

static_assert(sizeof(DecalLightRecord) == 64);

struct DecalLight
{
    DecalLightRecord record;
    // DecalInstance::key: orders the lights within their group; the group's ID in the light table is its first member's
    // ("decal-light-group:<key>").
    std::uint64_t key = 0;
    // The quad's bounding radius (m), and its emission luminance x area x the share its textures are assumed to emit (nit m^2)
    // for the candidate power proxy.
    float radius = 0.0f;
    double emittedLuminanceArea = 0.0;
};

// The share of their emission factor the candidate power proxy assumes a textured decal emits.
inline constexpr double DecalTextureEmissionShare = 0.5;

// p5-emissive-lights cost pass: decal lights enter the light table in groups, one table light per group, as an emissive mesh
// enters it once for all its triangles. The light samplers' walks visit each table light that reaches a point, so a few hundred
// neon decals as single lights made that walk hundreds of members longer; as groups they add a few. A group's sample picks
// one member by its power (emittedLuminanceArea, a CDF like a mesh light's over its triangles), then a point on its quad.
// Groups gather the lights whose centres share a GroupCellSize cube, at most GroupMemberLimit each (ordered by key, so the
// same lights give the same groups).
struct DecalLightGroup
{
    // Indices into the grouped span, in key order.
    std::vector<std::uint32_t> members;
    // The members' bounding sphere: their centres' mean, and the farthest member's distance plus its radius.
    double centre[3] = {};
    double radius = 0.0;
};

inline constexpr float DecalLightGroupCellSize = 4.0f;
inline constexpr std::uint32_t DecalLightGroupMemberLimit = 32;

std::vector<DecalLightGroup> GroupDecalLights(std::span<const DecalLight> lights);

// The marker of a group's record in the mesh light buffer (PATH_TRACE_DECAL_LIGHT_GROUP_MARKER): member count, member records'
// byte offset and the members' CDF's byte offset follow it.
inline constexpr std::uint32_t DecalLightGroupMarker = 0xFFFFFFFEu;

// p5-emissive-lights: which emissive decals are lights the path tracer samples, as emissive meshes are (MeshLights.h). A
// candidate is a visible decal whose material emits and casts light (GpuDecalMaterialFlags::CastsLight), in any blend mode but
// Accumulation (which adds no emission). At most `cap` become lights, the highest scores first: emission luminance x quad
// area (x DecalTextureEmissionShare when textured) over the squared distance from the camera (at least the quad's own
// radius). The rest reach their surroundings only through bounce rays, which find their emission at hits unweighted.
//
// The choice runs only when its inputs change: a visible decal added, removed, moved or restyled (DecalScene's light input
// version), a decal material row, the switch, or (only while there are more candidates than the cap) the camera moving
// ReselectDistance from where it last ran. Its cost follows the emissive decals, never the total. The chosen slots get
// their records' Light flag (DecalScene::SetLightSlots), which the path tracer's MIS weights read at hits.
class DecalLightSelection
{
public:
    static constexpr std::uint32_t DefaultCap = 256;
    static constexpr float ReselectDistance = 2.0f;

    // The cap (ENGINE_DECAL_LIGHT_CAP; 0 keeps the default).
    void SetCap(std::uint32_t cap);

    std::uint32_t Cap() const
    {
        return m_cap;
    }

    // Chooses the frame's decal lights (none while `enabled` is false) and flags them in the scene. True when the set changed.
    bool Update(DecalScene& scene, std::span<const GPUDecalMaterial> materials, std::uint64_t materialsVersion,
        const Vector3& camera, bool enabled);

    std::span<const DecalLight> Lights() const
    {
        return m_lights;
    }

    // Emissive decals that could be lights (those beyond the cap fall back to bounce light only).
    std::uint32_t CandidateCount() const
    {
        return m_candidateCount;
    }

    // How many times the choice ran (tests and the Editor's statistics).
    std::uint64_t SelectionCount() const
    {
        return m_selectionCount;
    }

private:
    struct Candidate
    {
        std::uint32_t slot = 0;
        double score = 0.0;
        DecalLight light;
    };

    std::uint32_t m_cap = DefaultCap;
    bool m_enabled = false;
    bool m_hasRun = false;
    std::uint64_t m_sceneVersion = 0;
    std::uint64_t m_materialsVersion = 0;
    Vector3 m_camera;
    std::uint32_t m_candidateCount = 0;
    std::uint64_t m_selectionCount = 0;
    std::vector<Candidate> m_candidates;
    std::vector<DecalLight> m_lights;
    std::vector<std::uint32_t> m_slots;
};

// The light of one decal (the quad of its box's middle plane, facing the way it projects from), or false when it cannot
// emit (no emission, a degenerate box). Exposed for the tests.
bool BuildDecalLight(const DecalInstance& instance, const GPUDecalMaterial& material, DecalLight& light);
