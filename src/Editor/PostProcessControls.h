#pragma once

#include "Scene/PostProcessSettings.h"

// Post processing (build/postfx): the Editor's shared controls for a look, a camera lens and a Post Volume. Each edits its value in
// place (the caller passes a copy of the stored value) and returns true when an edit finished: a checkbox or combo changed, or a
// slider or field was released. The caller then commits the copy as one undoable edit (or one settings change).
namespace PostProcessControls
{
    // Bloom, sun glare, halation, ghosts and the color grade. `lutAllowed`: the .cube LUT field (levels and the project only).
    bool DrawLook(PostLook& look, bool lutAllowed);
    // Only the grade's controls (DrawLook draws them under its Color Grading header).
    bool DrawGrade(PostGrade& grade, bool lutAllowed);
    // The camera's optics and sensor: aperture blades, depth of field, motion blur, chromatic aberration, vignette, distortion,
    // grain and lens dirt.
    bool DrawLens(CameraLens& lens);
    // Shape, blend distance, priority, weight, then each group it overrides with that group's controls.
    bool DrawVolume(PostVolumeComponent& volume);
}
