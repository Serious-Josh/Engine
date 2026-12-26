#include "DemoContent/FileBackedDemoScene.h"
#include "Editor/InspectorLayout.h"
#include "Editor/Editor.h"
#include "Editor/ViewportLineClip.h"
#include "Physics/CollisionGeometry.h"
#include "Scene/FileSceneRuntime.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <utility>

#include <imgui.h>

namespace
{
    // Every outline drawn in the viewport together: ImGui builds each line every frame.
    constexpr std::size_t MaximumOutlineSegments = 6000;
    constexpr std::size_t MaximumOutlines = 16;

    std::string ByteText(std::size_t bytes)
    {
        char text[32];
        std::snprintf(text, sizeof(text), bytes < 1024 * 1024 ? "%.1f KiB" : "%.2f MiB",
            static_cast<double>(bytes) / (bytes < 1024 * 1024 ? 1024.0 : 1024.0 * 1024.0));
        return text;
    }
}

Physics::PhysicsComponent Editor::WithColliderType(const FileBackedDemoScene& owner, const SceneObjectDocument& object,
    Physics::ColliderType type)
{
    Physics::PhysicsComponent edited = *object.physics;
    edited.colliderType = type;

    if(type == Physics::ColliderType::Mesh)
    {
        edited.bodyType = Physics::BodyType::Static;
    }

    if(Physics::UsesCollisionGeometry(type))
    {
        const auto metadata = owner.m_runtime->GetObjectMetadata(object.id);
        const auto& objects = owner.GetScene().GetSlots();
        const Mesh* const mesh = metadata && metadata->runtimeIndex < objects.size() ? objects.GetMesh(metadata->runtimeIndex) : nullptr;

        if(mesh)
        {
            constexpr float thinnest = 0.001f;
            const Vector3 size = mesh->GetBounds().max - mesh->GetBounds().min;
            edited.boxDimensions = {(std::max)(size.x, thinnest), (std::max)(size.y, thinnest), (std::max)(size.z, thinnest)};
        }
    }

    return edited;
}

void Editor::DrawCollisionDataControls(FileBackedDemoScene& owner, const SceneObjectMetadata& selection, const SceneObjectDocument& object)
{
    const Physics::PhysicsComponent& physics = *object.physics;
    const bool hull = physics.colliderType == Physics::ColliderType::ConvexHull;
    ImGui::TextWrapped(hull ? "Collides as the mesh's convex hull: hollows and holes are filled." :
        "Collides with the mesh's triangles. Static bodies only; characters and moving bodies can touch and enter it.");

    if(!hull)
    {
        // Index 0 is Automatic (-1), then the levels of detail from the full mesh on.
        int choice = physics.collisionLevel - Physics::PhysicsComponent::AutomaticCollisionLevel;

        if(InspectorLayout::Combo("Mesh Detail", &choice, "Automatic\0Full mesh\0Level 1\0Level 2\0Level 3\0Level 4\0Level 5\0Level 6\0Level 7\0"))
        {
            Physics::PhysicsComponent edited = physics;
            edited.collisionLevel = choice + Physics::PhysicsComponent::AutomaticCollisionLevel;
            CommitObjectPhysics(owner, selection, object.physics, edited);
        }

        if(ImGui::IsItemHovered())
        {
            ImGui::SetTooltip("Which level of detail of the mesh to collide with.\n"
                "Automatic: the coarsest one that stays within 2 cm of the full mesh (at scale 1).\n"
                "A level the mesh does not have falls back to its coarsest.");
        }
    }

    if(!m_collisionDataProvider || object.meshReference.empty())
    {
        InspectorLayout::TextDisabled("This object has no mesh: it collides with nothing.");
        return;
    }

    const MeshCollisionLibrary::Result result =
        m_collisionDataProvider(object.meshReference, physics.colliderType, physics.collisionLevel);

    switch(result.state)
    {
    case MeshCollisionLibrary::State::Preparing:
        InspectorLayout::TextDisabled("Preparing the collision data...");
        break;
    case MeshCollisionLibrary::State::Failed:
        InspectorLayout::TextLine("This mesh cannot collide: %s", result.error.c_str());
        break;
    case MeshCollisionLibrary::State::Ready:
        InspectorLayout::TextDisabled(hull ? "%zu faces, %zu corners, %s; shared by every object with this mesh." :
            "%zu triangles, %zu vertices, %s; shared by every object with this mesh.", result.geometry->GetFaceCount(),
            result.geometry->GetVertexCount(), ByteText(result.geometry->GetByteCount()).c_str());
        break;
    }
}

void Editor::DrawCollisionOverlay(const IDemoScene& scene, ImDrawList& draw, const Matrix4& viewProjection, ImVec2 origin, ImVec2 size)
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(&scene);

    if(!m_showPhysicsColliders || !m_collisionDataProvider || !owner || !owner->m_runtime)
    {
        m_collisionOutlines.clear();
        return;
    }

    const SceneEcsShadow* const shadow = owner->m_runtime->GetEcsShadow();
    const auto& objects = owner->GetScene().GetSlots();
    const std::array<float, 2> screenOrigin{origin.x, origin.y};
    const std::array<float, 2> screenSize{size.x, size.y};
    std::erase_if(m_collisionOutlines, [](const CollisionOutline& outline) { return outline.geometry.expired(); });
    std::size_t segments = 0;

    for(std::size_t index = 0; shadow && index < (std::min)(m_selectedObjects.size(), MaximumOutlines); ++index)
    {
        const std::size_t slot = m_selectedObjects[index];
        const Ecs::Entity entity = slot < objects.size() ? shadow->Registry().EntityAt(static_cast<std::uint32_t>(slot)) : Ecs::NullEntity;

        if(entity == Ecs::NullEntity)
        {
            continue;
        }

        const auto* physics = shadow->Registry().TryGet<Physics::PhysicsComponent>(entity);
        const auto* renderer = shadow->Registry().TryGet<SceneEcs::MeshRenderer>(entity);

        if(!physics || !renderer || !Physics::UsesCollisionGeometry(physics->colliderType) || renderer->meshReference.empty())
        {
            continue;
        }

        const MeshCollisionLibrary::Result data =
            m_collisionDataProvider(renderer->meshReference, physics->colliderType, physics->collisionLevel);

        if(!data.geometry)
        {
            continue;
        }

        auto outline = std::ranges::find_if(m_collisionOutlines, [&](const CollisionOutline& candidate)
        {
            return candidate.geometry.lock() == data.geometry;
        });

        if(outline == m_collisionOutlines.end())
        {
            m_collisionOutlines.push_back({data.geometry, data.geometry->EdgeLines(MaximumOutlineSegments)});
            outline = std::prev(m_collisionOutlines.end());
        }

        if(segments + outline->lines.size() / 2 > MaximumOutlineSegments)
        {
            continue;
        }

        segments += outline->lines.size() / 2;
        const Matrix4 model = objects[slot].GetPresentationTransform().currentModel *
            Matrix4::Translation(physics->colliderLocalPositionOffset);
        const auto toWorld = [&](const Vector3& point)
        {
            return Vector3{model.m[0][0] * point.x + model.m[0][1] * point.y + model.m[0][2] * point.z + model.m[0][3],
                model.m[1][0] * point.x + model.m[1][1] * point.y + model.m[1][2] * point.z + model.m[1][3],
                model.m[2][0] * point.x + model.m[2][1] * point.y + model.m[2][2] * point.z + model.m[2][3]};
        };

        for(std::size_t line = 0; line + 1 < outline->lines.size(); line += 2)
        {
            const auto segment = ViewportLineClip::Project(viewProjection, toWorld(outline->lines[line]),
                toWorld(outline->lines[line + 1]), screenOrigin, screenSize);

            if(segment)
            {
                draw.AddLine(ImVec2(segment->start[0], segment->start[1]), ImVec2(segment->end[0], segment->end[1]),
                    IM_COL32(60, 230, 90, 170), 1.0f);
            }
        }
    }
}
