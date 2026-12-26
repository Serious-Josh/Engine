#pragma once

#include "assets/SurfaceUV.h"

#include <cmath>
#include <algorithm>
#include <string>

// UV tiling per mesh and object (decisions U2/U3, Josh 2026-12-24): an object's own texture coordinate settings. Optional:
// without it the object uses its mesh's per-slot defaults (AssetRecord::defaultUVTransforms), and an engine primitive's UVs
// follow its size at 1 m per repeat. Edited from the Inspector's material slot rows; no new scene schema (as Render Options).
struct SurfaceUVComponent
{
    // Engine primitives only (Cube, Sphere): UVs from the object's real size, so a scaled box keeps its texel density
    // instead of stretching one texture across each face. On by default, also for primitives placed before the option.
    bool followObjectSize = true;
    // Engine primitives only: the size in metres one texture repeat covers when followObjectSize is on.
    float textureSize = 1.0f;
    // Per material slot (the mesh's stable slot id): the object's override of the mesh default, sorted by slot id
    // (SurfaceUV::SetSlot keeps it so). A slot without an entry inherits; the Inspector's reset arrow removes the entry. A
    // vector rather than a map: ECS pools need components whose move cannot throw, and MSVC's std::map move allocates.
    std::vector<MeshSlotUVTransform> slots;

    bool operator==(const SurfaceUVComponent&) const = default;

    static constexpr float MaximumTextureSize = SurfaceUV::MaximumTextureSize;
    static constexpr float MinimumTextureSize = SurfaceUV::MinimumTextureSize;
};

inline bool ValidateSurfaceUVComponent(const SurfaceUVComponent& component, std::string* error)
{
    const auto fail = [&](const char* message)
    {
        if(error)
        {
            *error = message;
        }

        return false;
    };

    if(!std::isfinite(component.textureSize) || component.textureSize < SurfaceUVComponent::MinimumTextureSize ||
        component.textureSize > SurfaceUVComponent::MaximumTextureSize)
    {
        return fail("Surface UV texture size must be between 0.001 and 100000 m.");
    }

    for(std::size_t index = 0; index < component.slots.size(); ++index)
    {
        const auto& [slot, transform] = component.slots[index];

        if(slot.empty())
        {
            return fail("A Surface UV slot override needs a slot id.");
        }

        if(index > 0 && !(component.slots[index - 1].slot < slot))
        {
            return fail("Surface UV slot overrides must be sorted by slot id, each slot once.");
        }

        if(!SurfaceUV::IsValid(transform))
        {
            return fail("Surface UV tiling must be positive and its values finite.");
        }
    }

    return true;
}
