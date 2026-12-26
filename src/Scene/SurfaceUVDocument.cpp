#include "Scene/SurfaceUVDocument.h"

#include "assets/AssetRecord.h"
#include "assets/ImportedMesh.h"
#include "Scene/SceneDocument.h"

#include <cmath>
#include <set>
#include <unordered_map>

namespace SurfaceUV
{
    Matrix4 DocumentWorld(const SceneDocument& document, const SceneObjectDocument& object)
    {
        std::unordered_map<std::string_view, const SceneObjectDocument*> byID;
        byID.reserve(document.objects.size());

        for(const SceneObjectDocument& candidate : document.objects)
        {
            byID.emplace(candidate.id, &candidate);
        }

        Matrix4 world = object.transform.GetModelMatrix();
        std::set<std::string_view> visited{object.id};
        const SceneObjectDocument* current = &object;

        while(!current->parentID.empty())
        {
            const auto parent = byID.find(current->parentID);

            if(parent == byID.end() || !visited.insert(parent->first).second)
            {
                break;
            }

            current = parent->second;
            world = current->transform.GetModelMatrix() * world;
        }

        return world;
    }

    std::array<float, 3> WorldSize(const Matrix4& world, const ImportedMesh& geometry) noexcept
    {
        std::array<float, 3> size{1.0f, 1.0f, 1.0f};
        const float extent[3] = {geometry.boundsMax.x - geometry.boundsMin.x, geometry.boundsMax.y - geometry.boundsMin.y,
            geometry.boundsMax.z - geometry.boundsMin.z};

        for(int column = 0; column < 3; ++column)
        {
            const float x = world.m[0][column];
            const float y = world.m[1][column];
            const float z = world.m[2][column];
            const float length = std::sqrt(x * x + y * y + z * z);
            const float local = std::isfinite(extent[column]) && extent[column] > 0.0f ? extent[column] : 1.0f;
            size[column] = std::isfinite(length) && length > 0.0f ? length * local : local;
        }

        return size;
    }

    bool MayNeedCopy(const SceneObjectDocument& object, const AssetRecord* record)
    {
        if(object.meshReference.empty())
        {
            return false;
        }

        const bool primitive = record && PrimitiveShapeForPath(record->relativePath.generic_string()) != PrimitiveUVShape::None;
        const bool follows = !object.surfaceUV || object.surfaceUV->followObjectSize;
        return (object.surfaceUV && !object.surfaceUV->slots.empty()) || (primitive && follows) ||
            (record && !record->defaultUVTransforms.empty());
    }

    BakeSpec ResolveDocumentObject(const SceneDocument& document, const SceneObjectDocument& object, const AssetRecord* record,
        const ImportedMesh& base, const LegacyLookup& legacy)
    {
        const bool primitive = record && PrimitiveShapeForPath(record->relativePath.generic_string()) != PrimitiveUVShape::None;
        return ResolveObject(object, record, base, primitive ? DocumentWorld(document, object) : Matrix4::Identity(), legacy);
    }

    BakeSpec ResolveObject(const SceneObjectDocument& object, const AssetRecord* record, const ImportedMesh& base,
        const Matrix4& world, const LegacyLookup& legacy)
    {
        ResolveInput input;
        input.overrides = object.surfaceUV ? &object.surfaceUV->slots : nullptr;
        input.meshDefaults = record ? &record->defaultUVTransforms : nullptr;
        input.primitive = record ? PrimitiveShapeForPath(record->relativePath.generic_string()) : PrimitiveUVShape::None;
        input.followObjectSize = object.surfaceUV ? object.surfaceUV->followObjectSize : true;
        input.textureSize = object.surfaceUV ? object.surfaceUV->textureSize : 1.0f;

        if(input.primitive != PrimitiveUVShape::None && input.followObjectSize)
        {
            input.worldSize = WorldSize(world, base);
        }

        for(const MeshMaterialSlot& slot : base.metadata.materialSlots)
        {
            const auto bound = object.materialSlotBindings.find(slot.id);
            const std::string& material = bound != object.materialSlotBindings.end() ? bound->second : object.materialReference;
            input.slots.emplace_back(slot.id, legacy && !material.empty() ? legacy(material) : UVTransform{});
        }

        return ResolveBake(input);
    }
}
