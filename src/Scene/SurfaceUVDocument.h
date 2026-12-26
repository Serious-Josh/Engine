#pragma once

// UV tiling per mesh and object (U1-U3): an authored object's bake, resolved from documents alone, for the paths that have no
// running scene: Build Game's cook (each tiled object draws a cooked copy of its mesh) and the Local Level stand-in bake.
// The same rule as the editor's SurfaceUVPresenter (SurfaceUV::ResolveBake), with the world size from the document's
// parent chain instead of a presented slot.

#include "assets/SurfaceUV.h"
#include "Math/Matrix4.h"

#include <array>
#include <functional>
#include <string>

struct AssetRecord;
struct ImportedMesh;
struct SceneDocument;
struct SceneObjectDocument;

namespace SurfaceUV
{
    // The object's world matrix: parent * child along its parentID chain (stops at a missing parent or a cycle).
    Matrix4 DocumentWorld(const SceneDocument& document, const SceneObjectDocument& object);

    // The object's size along its local axes in metres: the geometry's bounds extent times the world's column lengths.
    std::array<float, 3> WorldSize(const Matrix4& world, const ImportedMesh& geometry) noexcept;

    // Whether the object can need a copy at all (an override, a mesh slot default, or an engine primitive following its size),
    // before any geometry or material is read. `record`: the mesh's registry record (null: not a registered mesh).
    bool MayNeedCopy(const SceneObjectDocument& object, const AssetRecord* record);

    // The legacy tiling a material reference applies itself (MaterialAssetData::legacyUvTiling/Offset); identity when unknown.
    using LegacyLookup = std::function<UVTransform(const std::string& materialReference)>;

    // The object's bake on `base` (its mesh's geometry: slots and bounds) at `world`. Empty: the object draws its mesh as it is.
    BakeSpec ResolveObject(const SceneObjectDocument& object, const AssetRecord* record, const ImportedMesh& base,
        const Matrix4& world, const LegacyLookup& legacy);
    // The same with the world from the document's parent chain (DocumentWorld).
    BakeSpec ResolveDocumentObject(const SceneDocument& document, const SceneObjectDocument& object, const AssetRecord* record,
        const ImportedMesh& base, const LegacyLookup& legacy);
}
