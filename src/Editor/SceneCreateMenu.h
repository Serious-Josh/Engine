#pragma once

// The scene Create menu, shared by the Hierarchy's "+" button and the viewport's Ctrl+right-click menu, so both always
// offer the same entries. Add new creatable object types here; each caller turns the returned choice into a request.
#include "assets/PrimitiveMeshAssets.h"
#include "Scene/LightComponent.h"
#include "imgui.h"

#include <optional>

struct SceneCreateChoice
{
    enum class Kind
    {
        Empty,
        Camera,
        Light,
        Decal,
        ProbeVolume,
        Primitive
    };

    Kind kind = Kind::Empty;
    LightType light = LightType::Point;
    ScenePrimitive primitive = ScenePrimitive::Cube;
};

// Draws the menu entries inside an open popup or menu; the picked entry, once.
inline std::optional<SceneCreateChoice> DrawSceneCreateMenuItems()
{
    std::optional<SceneCreateChoice> choice;
    const auto pick = [&choice](SceneCreateChoice::Kind kind)
    {
        choice = SceneCreateChoice{};
        choice->kind = kind;
    };

    // Top level, not a primitive: a Transform-only object with no mesh or material.
    if(ImGui::MenuItem("Empty Object"))
    {
        pick(SceneCreateChoice::Kind::Empty);
    }

    // Top level: a meshless object carrying only a Camera component.
    if(ImGui::MenuItem("Camera"))
    {
        pick(SceneCreateChoice::Kind::Camera);
    }

    // Top level: meshless objects carrying only a Light component of the chosen type.
    if(ImGui::BeginMenu("Light"))
    {
        const auto light = [&](const char* label, LightType type)
        {
            if(ImGui::MenuItem(label))
            {
                pick(SceneCreateChoice::Kind::Light);
                choice->light = type;
            }
        };

        light("Point Light", LightType::Point);
        light("Spot Light", LightType::Spot);
        light("Directional Light", LightType::Directional);
        // Area lights (2026-12-23): a Rectangle panel (Shape switches it to a Disk).
        light("Area Light", LightType::Area);
        ImGui::EndMenu();
    }

    // Top level: a meshless object carrying only a Decal, placed with a click on a surface.
    if(ImGui::MenuItem("Decal"))
    {
        pick(SceneCreateChoice::Kind::Decal);
    }

    // Top level: meshless objects carrying only a Steam Audio component.
    if(ImGui::BeginMenu("Steam Audio"))
    {
        if(ImGui::MenuItem("Probe Volume"))
        {
            pick(SceneCreateChoice::Kind::ProbeVolume);
        }

        ImGui::EndMenu();
    }

    if(ImGui::BeginMenu("Create Primitive"))
    {
        if(ImGui::MenuItem("Cube"))
        {
            pick(SceneCreateChoice::Kind::Primitive);
            choice->primitive = ScenePrimitive::Cube;
        }

        if(ImGui::MenuItem("Sphere"))
        {
            pick(SceneCreateChoice::Kind::Primitive);
            choice->primitive = ScenePrimitive::Sphere;
        }

        ImGui::EndMenu();
    }

    return choice;
}
