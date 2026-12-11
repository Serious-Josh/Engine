#pragma once

#include "Scene/Scene.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

class Mesh;
struct Material;

// ECS phase 9 (9a): what the renderer, ray tracing and the per-frame captures read per render slot, behind one read-only view:
// the slot's resident binding (mesh, material, per-slot materials), its presented world (current and previous model), whether
// it renders, its state, and the scene's change lists and revisions. Non-owning and inline (no per-call cost). ECS phase 9
// (9h-5): over the scene's RenderSlotTable.
class RenderSlotView
{
public:
    explicit RenderSlotView(const Scene& scene) noexcept : m_scene(&scene), m_slots(&scene.GetSlots()),
        m_bindings(scene.GetSlots().GetBindings()), m_hidden(scene.GetHiddenSlots()) {}
    // A candidate's slots (a membership build from proposed bindings): the scene's slots with `bindings` (one per slot) in place
    // of their resident ones.
    RenderSlotView(const Scene& scene, std::span<const RenderSlotBinding> bindings) noexcept : m_scene(&scene),
        m_slots(&scene.GetSlots()), m_bindings(bindings), m_hidden(scene.GetHiddenSlots()) {}

    std::size_t Count() const noexcept
    {
        return m_bindings.size();
    }

    Mesh* GetMesh(RenderObjectID slot) const noexcept
    {
        return m_bindings[slot].mesh;
    }

    Material* GetMaterial(RenderObjectID slot) const noexcept
    {
        return m_bindings[slot].material;
    }

    // The material of a mesh material slot: its per-slot binding, else the object's material.
    Material* GetSlotMaterial(RenderObjectID slot, const std::string& materialSlot) const noexcept
    {
        return m_bindings[slot].GetSlotMaterial(materialSlot);
    }

    const std::map<std::string, Material*>& GetSlotMaterials(RenderObjectID slot) const noexcept
    {
        return m_bindings[slot].slotMaterials;
    }

    bool AreMaterialsDeferred(RenderObjectID slot) const noexcept
    {
        return m_bindings[slot].materialsDeferred;
    }

    PresentationTransform GetPresentationTransform(RenderObjectID slot) const
    {
        return m_slots->GetPresentationTransform(slot);
    }

    // The current presented model alone (no previous-model composition).
    Matrix4 GetPresentationModel(RenderObjectID slot) const
    {
        return m_slots->GetPresentationModel(slot);
    }

    const Transform* GetPresentedLocal(RenderObjectID slot) const noexcept
    {
        return m_slots->GetPresentedLocal(slot);
    }

    const Transform* GetPreviousPresentedLocal(RenderObjectID slot) const noexcept
    {
        return m_slots->GetPreviousPresentedLocal(slot);
    }

    // Foliage wind (RenderSlotTable::GetSwayedLocal): a swaying slot's authored local and its current sway.
    const Transform* GetSwayedLocal(RenderObjectID slot) const noexcept
    {
        return m_slots->GetSwayedLocal(slot);
    }

    const Matrix4* GetCurrentWindSway(RenderObjectID slot) const noexcept
    {
        return m_slots->GetCurrentWindSway(slot);
    }

    const Transform* GetPreviousSwayedLocal(RenderObjectID slot) const noexcept
    {
        return m_slots->GetPreviousSwayedLocal(slot);
    }

    const Matrix4* GetPreviousWindSway(RenderObjectID slot) const noexcept
    {
        return m_slots->GetPreviousWindSway(slot);
    }

    // The physics pose presented for the slot (Play, a simulated body), else none.
    std::optional<Physics::Pose> GetPhysicsPresentationPose(RenderObjectID slot) const noexcept
    {
        return m_slots->GetPhysicsPresentationPose(slot);
    }

    // The slot's authored local transform (motion, bounds and collider readers that need the presented scale).
    const Transform& GetLocalTransform(RenderObjectID slot) const noexcept
    {
        return m_slots->GetLocalTransform(slot);
    }

    bool IsRendered(RenderObjectID slot) const noexcept
    {
        return !(slot < m_hidden.size() && m_hidden[slot] != 0);
    }

    bool IsLive(RenderObjectID slot) const noexcept
    {
        return m_slots->IsSlotLive(slot);
    }

    Scene::SlotState GetSlotState(RenderObjectID slot) const noexcept
    {
        return m_slots->GetSlotState(slot);
    }

    std::span<const std::uint8_t> GetHiddenSlots() const noexcept
    {
        return m_hidden;
    }

    const std::vector<RenderObjectID>& GetChangedTransforms() const
    {
        return m_slots->GetChangedTransforms();
    }

    const std::vector<RenderObjectID>& GetChangedPresentationTransforms() const noexcept
    {
        return m_slots->GetChangedPresentationTransforms();
    }

    std::uint64_t GetStructureRevision() const
    {
        return m_scene->GetStructureRevision();
    }

    // Whether any slot presents `mesh`.
    bool Presents(const Mesh* mesh) const noexcept
    {
        for(const RenderSlotBinding& binding : m_bindings)
        {
            if(binding.mesh == mesh)
            {
                return true;
            }
        }

        return false;
    }

    const Scene& GetScene() const noexcept
    {
        return *m_scene;
    }

    const RenderSlotBinding& GetBinding(RenderObjectID slot) const noexcept
    {
        return m_bindings[slot];
    }

    // Every slot's binding, for a membership candidate's proposed copy (its own view over the copy with the arriving bindings).
    std::span<const RenderSlotBinding> GetBindings() const noexcept
    {
        return m_bindings;
    }

private:
    const Scene* m_scene;
    const RenderSlotTable* m_slots;
    std::span<const RenderSlotBinding> m_bindings;
    std::span<const std::uint8_t> m_hidden;
};
