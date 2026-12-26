#pragma once

#include <array>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct ImportedMesh;
struct MeshMetadata;

// UV tiling per mesh and object (decisions U1-U3, Josh 2026-12-24). A material says what a surface looks like; the mesh and
// the object say how big it is on this geometry:
//   - a mesh asset has an optional default per material slot (Mesh tab, AssetRecord::defaultUVTransforms);
//   - a scene object may override it per slot (SurfaceUVComponent::slots, Inspector material slots);
//   - an engine primitive (Cube, Sphere) object gets UVs from its real size (SurfaceUVComponent::followObjectSize, on by
//     default, textureSize metres per repeat).
// The effective transform of an object's slot is its override, else the mesh default, else the legacy tiling of the slot's
// material (materials saved before U1, MaterialAssetData::legacyUvTiling), else the identity. It reaches the renderer baked
// into a per-object copy of the mesh (SurfaceUVPresenter): every render path then sees it as ordinary UVs.

// uv' = uv * tiling + offset. Tiling is positive and finite (a mirrored axis would need the tangent frame flipped).
struct UVTransform
{
    std::array<float, 2> tiling{1.0f, 1.0f};
    std::array<float, 2> offset{0.0f, 0.0f};

    bool IsIdentity() const noexcept
    {
        return tiling[0] == 1.0f && tiling[1] == 1.0f && offset[0] == 0.0f && offset[1] == 0.0f;
    }

    bool operator==(const UVTransform&) const = default;
};

// A mesh asset's default transform for one material slot (by the slot's stable id).
struct MeshSlotUVTransform
{
    std::string slot;
    UVTransform transform;

    bool operator==(const MeshSlotUVTransform&) const = default;
};

// The engine primitive a mesh asset is (PrimitiveMeshAssets::Ensure writes Meshes/EnginePrimitive_<Name>_v1.fbx), if any.
enum class PrimitiveUVShape
{
    None,
    Cube,
    Sphere
};

namespace SurfaceUV
{
    // The smallest tiling the editors and readers accept (0 would collapse every texel to one point).
    inline constexpr float MinimumTiling = 0.001f;
    inline constexpr float MinimumTextureSize = 0.001f;
    inline constexpr float MaximumTextureSize = 100000.0f;

    // Finite values and positive tiling. Inline so the asset readers that link no other part of this module can use it.
    inline bool IsValid(const UVTransform& transform) noexcept
    {
        const auto finite = [](float value) { return value == value && value - value == 0.0f; };
        return finite(transform.tiling[0]) && finite(transform.tiling[1]) && finite(transform.offset[0]) &&
            finite(transform.offset[1]) && transform.tiling[0] > 0.0f && transform.tiling[1] > 0.0f;
    }

    // `first` then `then`: uv' = (uv * first.tiling + first.offset) * then.tiling + then.offset.
    UVTransform Compose(const UVTransform& first, const UVTransform& then) noexcept;

    // What to bake into the geometry so that the material's own transform (`applied`, a legacy material tiling) afterwards
    // gives `wanted`: Compose(Relative(wanted, applied), applied) == wanted.
    UVTransform Relative(const UVTransform& wanted, const UVTransform& applied) noexcept;

    // The effective transform of a slot: the object's override, else the mesh default, else the material's legacy tiling,
    // else the identity. Null means "not set".
    UVTransform Effective(const UVTransform* objectOverride, const UVTransform* meshDefault,
        const UVTransform* legacyMaterial) noexcept;

    const UVTransform* FindSlot(const std::vector<MeshSlotUVTransform>& defaults, std::string_view slot) noexcept;

    // JSON form {"tiling":[u,v],"offset":[u,v]} with members omitted at their identity values. Read: false and `error` on bad
    // data (wrong types, non-finite numbers, tiling <= 0).
    std::string ToJsonText(const UVTransform& transform);
    bool FromJsonText(std::string_view text, UVTransform& transform, std::string& error);

    // Sets or replaces a slot's entry, keeping the list sorted by slot id (SurfaceUVComponent::slots is kept sorted so that
    // equal components compare and serialize equal). EraseSlot: false when the slot had no entry.
    void SetSlot(std::vector<MeshSlotUVTransform>& slots, std::string_view slot, const UVTransform& transform);
    bool EraseSlot(std::vector<MeshSlotUVTransform>& slots, std::string_view slot);

    // Per-slot lists (SurfaceUVComponent::slots) as compact JSON text {"<slot>":{...},...}, sorted by slot. Read: the list
    // comes back sorted; false and `error` on a bad entry or an empty slot id.
    std::string SlotsToJsonText(const std::vector<MeshSlotUVTransform>& slots);
    bool SlotsFromJsonText(std::string_view text, std::vector<MeshSlotUVTransform>& slots, std::string& error);

    PrimitiveUVShape PrimitiveShapeForPath(std::string_view relativePath) noexcept;

    // Engine primitives with "UVs follow object size": the per-axis UV scale of a unit primitive scaled by `scale` (object
    // world scale, metres per mesh unit already applied), for a texture that repeats every `textureSize` metres.
    //   Cube: each face's UVs span its real extent: X faces (Z, Y), Y faces (X, Z), Z faces (X, Y).
    //   Sphere: u spans the circumference (pi * diameter), v the half circumference, with the average scale.
    // Factors are rounded to 1/1024 so objects whose sizes differ by less than that share one generated mesh.
    struct PrimitiveScale
    {
        PrimitiveUVShape shape = PrimitiveUVShape::None;
        std::array<float, 3> scale{1.0f, 1.0f, 1.0f};
        float textureSize = 1.0f;

        bool operator==(const PrimitiveScale&) const = default;
    };
    float QuantiseFactor(float factor) noexcept;
    std::array<float, 2> CubeFaceFactors(const PrimitiveScale& primitive, const float normal[3]) noexcept;
    std::array<float, 2> SphereFactors(const PrimitiveScale& primitive) noexcept;

    // What a per-object copy of a mesh needs: the real-size primitive scale (shape None: none) and the per-slot transforms to
    // bake (identity entries may be left out). Empty: the object draws the shared mesh.
    struct BakeSpec
    {
        PrimitiveScale primitive;
        std::map<std::string, UVTransform> slots;

        bool Empty() const noexcept;
        bool operator==(const BakeSpec&) const = default;
        // A stable text key (dedupe and cooked mesh identity).
        std::string Key() const;
    };

    // Applies `spec` to every level of `geometry` in place: real-size primitive factors first, then each submesh's slot
    // transform. A vertex shared by submeshes of slots with different transforms is duplicated (with its color, morph and wind
    // values) so each keeps its own UV. Tangents keep their direction (positive scales); displacement welding data is cleared
    // (the preparation job rebuilds it). False and `error` when the geometry's metadata does not match its indices.
    bool Bake(ImportedMesh& geometry, const BakeSpec& spec, std::string* error = nullptr);

    // What one object draws (the editor's SurfaceUVPresenter, Build Game's cook and the level proxy bake all resolve it here):
    //   slots: the mesh's material slot ids, each with the legacy tiling its material applies itself (identity for most).
    //   overrides: the object's own per-slot transforms (SurfaceUVComponent::slots; null: none).
    //   meshDefaults: the mesh asset's per-slot defaults (AssetRecord::defaultUVTransforms).
    //   primitive: the engine primitive the mesh is (None for any other mesh), with followObjectSize and textureSize from the
    //   object (defaults true and 1 m) and `worldSize`, the object's size along its local axes in metres (mesh bounds extent
    //   times the world scale).
    // Each slot bakes Relative(Effective(override, default, legacy), legacy), so with the material's own transform the slot
    // ends at the effective transform. A cube whose real-size factors are all 1 bakes nothing for its size.
    struct ResolveInput
    {
        std::vector<std::pair<std::string, UVTransform>> slots;
        const std::vector<MeshSlotUVTransform>* overrides = nullptr;
        const std::vector<MeshSlotUVTransform>* meshDefaults = nullptr;
        PrimitiveUVShape primitive = PrimitiveUVShape::None;
        bool followObjectSize = true;
        float textureSize = 1.0f;
        std::array<float, 3> worldSize{1.0f, 1.0f, 1.0f};
    };
    BakeSpec ResolveBake(const ResolveInput& input);
}
