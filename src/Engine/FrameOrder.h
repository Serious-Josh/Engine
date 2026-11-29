#pragma once

#include <cstdint>

// ECS phase 7 (decision 4): the order of a frame's gameplay and presentation work. Within one Engine frame:
//   1. FrameStart        Engine::Frame begins (input, time).
//   2. ScriptUpdate      scripts' OnUpdate (GameRuntime::Update); their Character Controller requests are submitted.
//   3. PhysicsSteps      the fixed steps (ScenePhysicsSession::Step), which write the bodies' poses; contact and trigger
//                        events are taken after the last step.
//   4. Presentation      the poses are published (ApplyPhysicsPresentation: SimulationPose, the transform system's worlds),
//                        spawned entities' WorldTransform, audio poses.
//   5. AirCapture        AIR motors and Mist Emitters captured from the presented worlds (BuildAirFrameRequest).
//   6. Render            extraction (lights, transforms, instances) and command recording (Renderer::Render).
//   7. FrameBoundary     the presentation history advances (ClearChangedTransforms).
// A phase may repeat or be skipped (an Editor frame has no gameplay); it never runs after a later one in the same frame. Debug
// builds (ECS check on) report a violation as an ECS mismatch; Release builds compile the calls away.
namespace FrameOrder
{
enum class Phase : std::uint8_t
{
    FrameStart,
    ScriptUpdate,
    PhysicsSteps,
    Presentation,
    AirCapture,
    Render,
    FrameBoundary
};

#ifndef NDEBUG
void Enter(Phase phase) noexcept;
#else
inline void Enter(Phase) noexcept
{
}
#endif
}
