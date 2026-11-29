#pragma once

#include <map>
#include <string>

class Mesh;
struct Material;

// ECS phase 9 (9a-2): a render slot's resident binding: its GPU geometry, its object material, whether its packaged materials
// are still deferred, and its per-mesh-slot material borrows. A value type: the live slot's binding is the RenderSlotTable's
// (ECS phase 9, 9h-5) and written only through Scene's binding API (SetSlotBinding, SetSlotMesh, SetSlotMaterial, SwapSlotMaterials); the
// committed table, membership snapshots and candidates hold plain copies.
struct RenderSlotBinding
{
    // Resident GPU geometry only. A null pointer does not describe the authored
    // assignment, which file-backed scenes retain in SceneObjectDocument.
    Mesh* mesh = nullptr;

    Material* material = nullptr;
    // Packaged references retained in the document; no substitute GPU material.
    // Deferred objects must remain mesh-pending until packaged material admission.
    bool materialsDeferred = false;

    // Effective runtime borrows, not authored overrides. The document retains
    // overrides independently of geometry/metadata availability.
    // Pending objects may retain explicit overrides only, not a complete slot table.
    // Empty maps retain legacy fallback behavior.
    std::map<std::string, Material*> slotMaterials;

    Material* GetSlotMaterial(const std::string& slotID) const noexcept
    {
        const auto found = slotMaterials.find(slotID);
        return found == slotMaterials.end() ? material : found->second;
    }

    bool operator==(const RenderSlotBinding&) const = default;
};
