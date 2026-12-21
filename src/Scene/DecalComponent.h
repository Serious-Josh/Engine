#pragma once

#include "Ecs/EntityRef.h"

#include <cstdint>
#include <string>

// Decal phase P0 (design §6): a decal placed in a scene. The box is the object's own transform: its unit cube ([-0.5, 0.5]^3,
// before rotation and scale) projects along its local -Z onto every surface inside it. The material is a .decalmaterial asset.
struct DecalComponent
{
    static constexpr float MaximumAngleDegrees = 90.0f;

    // asset:<uuid> of a .decalmaterial; empty draws nothing.
    std::string material;
    // Higher priorities draw over lower ones where decals overlap.
    std::int32_t priority = 0;
    // MaterialDecalGroup bits: the receivers it may land on (a receiver's own groups AND this mask). Default: everything but
    // Glass and Foliage.
    std::uint32_t receiverMask = 0xCFu;
    // The receiver's surface against the box's projection direction: full strength up to the start angle, none past the end.
    float angleFadeStartDegrees = 60.0f;
    float angleFadeEndDegrees = 80.0f;
    // The fraction of the box's depth over which each end fades out.
    float depthFade = 0.1f;
    float opacity = 1.0f;
    // Stored for phase P2 (decals that follow a moving object); unused before it.
    Ecs::EntityRef parent;

    bool operator==(const DecalComponent&) const = default;
};

bool ValidateDecal(const DecalComponent& decal, std::string* error = nullptr);
