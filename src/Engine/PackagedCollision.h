#pragma once

#include "Physics/CollisionGeometry.h"
#include "Physics/PhysicsComponent.h"
#include "assets/AssetID.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

// Collision data in packaged games. Build Game cooks what each Mesh and Convex Hull collider of the game needs, once per mesh,
// collider type and level of detail, and stores it as a Game.eap Resource entry of its own (CollisionGeometry::Payload), so a level
// reads only its own. The game cooks from the mesh when an entry is absent or was made by another version.
namespace PackagedCollision
{
    // Every non-scene archive payload is written as version 1; CollisionGeometry's payload has its own revision.
    constexpr std::uint32_t PayloadVersion = 1;
    constexpr std::size_t MaximumPayloadBytes = 1024ull * 1024 * 1024;

    // The entry's identity, derived from its content's: the same collider always finds the same entry. `level` is
    // PhysicsComponent::collisionLevel and matters to Mesh colliders only.
    AssetID ID(const AssetID& mesh, Physics::ColliderType type, std::int32_t level);
}
