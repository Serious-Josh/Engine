// ECS phase 7: the Debug frame-order check (FrameOrder.h).
#include "Engine/FrameOrder.h"

#ifndef NDEBUG
#include "Scene/SceneEcsShadow.h"

#include <string>
#include <thread>

namespace FrameOrder
{
namespace
{
const char* NameOf(Phase phase) noexcept
{
    switch(phase)
    {
    case Phase::FrameStart:
        return "frame start";
    case Phase::ScriptUpdate:
        return "script update";
    case Phase::PhysicsSteps:
        return "physics steps";
    case Phase::Presentation:
        return "presentation";
    case Phase::AirCapture:
        return "AIR capture";
    case Phase::Render:
        return "render";
    case Phase::FrameBoundary:
        return "frame boundary";
    }

    return "unknown";
}
}

void Enter(Phase phase) noexcept
{
    // One frame at a time, on the thread that runs Engine::Frame (its first caller).
    static const std::thread::id owner = std::this_thread::get_id();
    static Phase last = Phase::FrameStart;

    if(std::this_thread::get_id() != owner || !SceneEcsShadow::CheckEnabled())
    {
        return;
    }

    if(phase != Phase::FrameStart && static_cast<std::uint8_t>(phase) < static_cast<std::uint8_t>(last))
    {
        try
        {
            SceneEcsShadow::ReportFailure("FrameOrder", std::string(NameOf(phase)) + " ran after " + NameOf(last) +
                " in the same frame");
        }
        catch(...)
        {
        }
    }

    last = phase;
}
}
#endif
