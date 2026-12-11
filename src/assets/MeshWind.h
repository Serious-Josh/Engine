#pragma once

#include <algorithm>
#include <cmath>
#include <compare>
#include <cstdint>
#include <cstring>
#include <vector>

struct ImportedMesh;
struct Vertex;

// Foliage wind (build/wind/RC_Brief.md): how an imported mesh moves in the wind. Chosen per mesh asset (Mesh Import
// options); part of the import inputs, so a change reimports the mesh.
enum class MeshWindProfile : std::uint8_t
{
    None,
    // Trees, bushes, grass: the whole plant sways about its root, branches bend, leaves flutter.
    Foliage,
    // Awnings, flags, banners: cloth fixed along one edge ripples, more towards its free edge.
    ClothRipple,
    // Hanging signs and lamps: the whole object swings about its top like a pendulum, without deforming.
    Hanging,
    // Thread Set cells only (generated, never an import option): cables swing span by span (Threads sway, W9).
    Thread,
    // An import option only (the default): the import picks Foliage, with the kind its shape suggests, for a mesh its levels
    // detect as foliage (leaves thinned into cards), and nothing for every other mesh. Never stored in a cooked mesh.
    Auto
};

// What kind of plant a Foliage mesh is: a preset of stiffness and strengths (MeshWind::Preset), or Custom values.
enum class MeshWindKind : std::uint8_t
{
    Custom,
    // A broadleaf tree: sways, its branches bob, its leaves flutter.
    Tree,
    // A conifer: stiffer, its branches bob less, its needles hardly flutter.
    Conifer,
    // A bush: little sway, lively branches and leaves.
    Bush,
    // Grass, reeds, flowers: soft, the whole blade bends (height squared), no branches.
    Grass
};

// Which side of a ClothRipple mesh is fixed (its bounds' face in mesh space; Y is up).
enum class MeshWindAnchor : std::uint8_t
{
    Top,
    Back,
    Front,
    Left,
    Right
};

// The import options of a mesh's wind (MeshImportUnits) and what the cooked mesh keeps of them for the renderer.
struct MeshWindParameters
{
    MeshWindProfile profile = MeshWindProfile::None;
    MeshWindAnchor anchor = MeshWindAnchor::Top;
    // Bending stiffness: 2 bends half as far (and sways a little faster), 0.5 twice as far.
    float stiffness = 1.0f;
    // Foliage: read the bend data from the mesh's vertex colours instead of analysing its shape (R branch bend, G leaf
    // flutter, B phase).
    bool fromVertexColors = false;
    // Foliage: the plant's kind, and how strongly it bends as a whole (with its sway), its branches bob and its leaves
    // flutter (1 = a Tree's). Steps of 1/StrengthSteps (the cooked mesh keeps a byte each).
    MeshWindKind kind = MeshWindKind::Tree;
    float bend = 1.0f;
    float branches = 1.0f;
    float flutter = 1.0f;

    static constexpr float MinimumStiffness = 0.25f;
    static constexpr float MaximumStiffness = 4.0f;
    static constexpr float StrengthSteps = 50.0f;
    static constexpr float MaximumStrength = 5.0f;

    bool IsValid() const noexcept
    {
        const auto strength = [](float value)
        {
            // On a step exactly as MeshWind::SnapStrength computes it (so a cooked byte reads back to the same value).
            return value >= 0.0f && value <= MaximumStrength && std::round(value * StrengthSteps) / StrengthSteps == value;
        };

        return profile <= MeshWindProfile::Auto && anchor <= MeshWindAnchor::Right && kind <= MeshWindKind::Grass &&
            stiffness >= MinimumStiffness && stiffness <= MaximumStiffness && strength(bend) && strength(branches) &&
            strength(flutter);
    }

    bool operator==(const MeshWindParameters&) const = default;
    auto operator<=>(const MeshWindParameters&) const = default;
};

// The wind stream: one RGBA8 value per vertex (R in the low byte), beside the vertex colours.
//   Foliage:     R branch bend weight, G leaf flutter weight, B phase, A unused (255).
//   ClothRipple: R ripple weight (0 on the fixed edge, 1 on the free one), G flutter weight, B phase, A the distance from the
//                fixed edge across the cloth (0 to 1), the travelling wave's coordinate.
//   Thread:      the vertex's span (index into the mesh's thread spans) in the high 16 bits, and how far along it the vertex
//                is (0 to 1 as 0 to 65535) in the low 16 bits; span 0xFFFF stands still.
// Hanging meshes have none: they swing whole.
namespace MeshWind
{
    // Whether meshes of this profile have a stream (they deform).
    inline bool Deforms(MeshWindProfile profile)
    {
        return profile == MeshWindProfile::Foliage || profile == MeshWindProfile::ClothRipple || profile == MeshWindProfile::Thread;
    }

    // A strength on the cooked mesh's steps (MeshWindParameters::StrengthSteps), within range.
    inline float SnapStrength(float value)
    {
        const float clamped = std::clamp(std::isfinite(value) ? value : 1.0f, 0.0f, MeshWindParameters::MaximumStrength);
        return std::round(clamped * MeshWindParameters::StrengthSteps) / MeshWindParameters::StrengthSteps;
    }

    // A kind's stiffness and strengths (Custom keeps the parameters' own). Keeps the profile, anchor and colour option.
    inline MeshWindParameters Preset(MeshWindParameters parameters, MeshWindKind kind)
    {
        parameters.kind = kind;

        switch(kind)
        {
        case MeshWindKind::Custom:
            break;
        case MeshWindKind::Tree:
            parameters.stiffness = 1.0f;
            parameters.bend = SnapStrength(1.0f);
            parameters.branches = SnapStrength(1.0f);
            parameters.flutter = SnapStrength(1.0f);
            break;
        case MeshWindKind::Conifer:
            parameters.stiffness = 1.4f;
            parameters.bend = SnapStrength(0.8f);
            parameters.branches = SnapStrength(0.6f);
            parameters.flutter = SnapStrength(0.36f);
            break;
        case MeshWindKind::Bush:
            parameters.stiffness = 0.8f;
            parameters.bend = SnapStrength(0.6f);
            parameters.branches = SnapStrength(1.2f);
            parameters.flutter = SnapStrength(1.1f);
            break;
        case MeshWindKind::Grass:
            parameters.stiffness = 0.6f;
            parameters.bend = SnapStrength(1.4f);
            parameters.branches = SnapStrength(0.0f);
            parameters.flutter = SnapStrength(0.5f);
            break;
        }

        return parameters;
    }

    // The furthest a wind pose moves any vertex from where it rests, in mesh units, for a mesh whose bounds' largest side is
    // `size`: the renderer clamps its poses to this and grows the mesh's culling bounds by it. Hanging meshes swing whole
    // (their transform moves), so they reach nothing here.
    inline float Reach(const MeshWindParameters& parameters, float size)
    {
        const float strength = parameters.profile == MeshWindProfile::Foliage ?
            (std::max)({parameters.bend, parameters.branches, parameters.flutter, 0.25f}) : 1.0f;
        const float share = parameters.profile == MeshWindProfile::Foliage ? 0.06f :
            parameters.profile == MeshWindProfile::ClothRipple ? 0.12f : 0.0f;
        return share * strength * size / parameters.stiffness;
    }

    // Threads sway: the furthest a Thread Set cell's spans (WindSpanFloats floats each: start, amount, end, phase, hang, sag,
    // flags, bundle offset) may move a vertex, with a margin for the tube's roll. WindSway clamps every span's swing to its
    // share of this; a bundle's winding (at most a radian about its centre line) adds up to the strand's bundle offset.
    inline float ThreadSpanReach(const float* span)
    {
        const float dx = span[4] - span[0];
        const float dy = span[5] - span[1];
        const float dz = span[6] - span[2];
        const float chord = std::sqrt(dx * dx + dy * dy + dz * dz);
        std::uint32_t flags = 0;
        std::memcpy(&flags, &span[12], sizeof(flags));
        const float bundle = std::sqrt(span[13] * span[13] + span[14] * span[14] + span[15] * span[15]);
        return span[3] * ((flags & 3u) != 0u ? 0.75f * chord : span[11]) + (span[3] > 0.0f ? bundle : 0.0f);
    }

    inline float ThreadReach(const std::vector<float>& spans)
    {
        float reach = 0.0f;

        for(std::size_t first = 0; first + 16 <= spans.size(); first += 16)
        {
            reach = (std::max)(reach, ThreadSpanReach(&spans[first]));
        }

        return reach > 0.0f ? reach + 0.02f : 0.0f;
    }

    // The stream of one level's geometry from its own vertices and triangles. Positional analysis only, so every level of a
    // mesh (and every part mesh of one tree) gets matching values where their surfaces meet. `colors` are the level's vertex
    // colours (used only with fromVertexColors; may be empty). Empty for a profile that does not deform.
    std::vector<std::uint32_t> Analyze(const MeshWindParameters& parameters, const std::vector<Vertex>& vertices,
        const std::vector<std::uint32_t>& indices, const std::vector<std::uint32_t>& colors);

    // The profile and kind Auto picks for `mesh` (after its levels: foliage is what they detected as foliage), as complete
    // parameters (a kind's preset); profile None for a mesh that is no foliage. Other profiles come back unchanged.
    MeshWindParameters Resolve(const MeshWindParameters& parameters, const ImportedMesh& mesh);

    // Fills ImportedMesh::windStream for level 0 and every coarser level (Analyze), and the mesh's wind parameters (Auto
    // resolved).
    void AnalyzeMesh(const MeshWindParameters& parameters, ImportedMesh& mesh);
}
