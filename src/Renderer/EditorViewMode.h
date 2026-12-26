#pragma once

#include <cstdint>

// The Editor scene view's draw mode (the viewport toolbar's Draw Mode dropdown, like Unity's scene view draw modes). Only Editor
// fly-camera frames use it; Game Play and packaged games always draw Lit.
//   Lit: the normal frame.
//   Unlit: base color (textures, vertex colors, parallax and cutouts as the G-buffer resolves them) plus the emission color.
//   Wireframe: the drawn triangles' edges on a plain background, hidden lines removed.
//   ShadedWireframe: the lit frame with the drawn triangles' edges over it, hidden lines removed.
//   TriangleDensity: the Debug UI's "Triangle density" view (RendererOptions::triangleDensity).
//   LodColors: the Debug UI's "Color levels of detail" view (RendererOptions::meshLevelColors).
// Unlit and the wireframes draw the frame's geometry again at the output extent after tone mapping (Renderer::RecordViewMode),
// so they show the triangles actually drawn: the chosen mesh levels, Thread cells and the displaced patches.
// TriangleDensity and LodColors add no pass of their own: Engine turns on the existing option for the frame (either the
// Debug UI checkbox or the Draw Mode shows it), so they cost what those checkboxes cost and work in every lighting mode.
//   Decals (decal phase P4): surfaces inside a decal cell colored by how many decals the cell lists (a heat map from blue,
//   one decal, to red, the cell's 32), with the 1 m cell grid drawn on them.
//   Accumulation (decal phase P4): the accumulation volume's amounts in false color (grime brown, soot black, dust tan, wetness
//   blue, snow white, ice cyan) with the 50 cm brick grid; surfaces without bricks keep their colors.
// Both color the G-buffer in the decal resolve (DecalResolve.hlsl), so they show in every lighting mode.
enum class EditorViewMode : std::uint8_t
{
    Lit,
    Unlit,
    Wireframe,
    ShadedWireframe,
    TriangleDensity,
    LodColors,
    Decals,
    Accumulation,
    // Matter MP2: the particle volumes' fill (live / capacity, a heat ramp), sprite overdraw (each layer adds a little) and tier
    // (Full green, Half yellow, Coast orange, Frozen blue), drawn in place of their light (MatterDraw.hlsl).
    MatterCount,
    MatterOverdraw,
    MatterTier,
    // Matter MP6 (design 12.3): what each particle is doing (lifted off a surface orange, beaded from mist cyan, a parcel white,
    // about to fold into mist purple, else grey), how its collision is found (none grey, depth green, AIR solids yellow, a hero ray
    // magenta) and the ember lights' sources (light-capable particles by temperature, the rest dim).
    MatterActivity,
    MatterCollision,
    MatterEmbers,
    Count
};

// True for the modes Renderer::RecordViewMode redraws (Unlit and the wireframes).
inline bool EditorViewModeRedraws(EditorViewMode mode)
{
    return mode == EditorViewMode::Unlit || mode == EditorViewMode::Wireframe || mode == EditorViewMode::ShadedWireframe;
}

inline const char* EditorViewModeName(EditorViewMode mode)
{
    switch(mode)
    {
    case EditorViewMode::Unlit:
        return "Unlit";
    case EditorViewMode::Wireframe:
        return "Wireframe";
    case EditorViewMode::ShadedWireframe:
        return "Shaded Wireframe";
    case EditorViewMode::TriangleDensity:
        return "Triangle Density";
    case EditorViewMode::LodColors:
        return "LOD Colors";
    case EditorViewMode::Decals:
        return "Decals";
    case EditorViewMode::Accumulation:
        return "Accumulation";
    case EditorViewMode::MatterCount:
        return "Matter Count";
    case EditorViewMode::MatterOverdraw:
        return "Matter Overdraw";
    case EditorViewMode::MatterTier:
        return "Matter Tier";
    case EditorViewMode::MatterActivity:
        return "Matter Activity";
    case EditorViewMode::MatterCollision:
        return "Matter Collision";
    case EditorViewMode::MatterEmbers:
        return "Matter Embers";
    default:
        return "Lit";
    }
}
