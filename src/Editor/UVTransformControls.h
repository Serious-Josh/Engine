#pragma once

#include "assets/SurfaceUV.h"

// UV tiling per mesh and object (U2): the Tiling and Offset fields of a material slot (Mesh tab defaults, Inspector
// overrides), with a reset arrow that returns to what the slot inherits. The fields edit `draft` while the user drags or
// types; Committed means one finished edit (release, Enter or focus loss) and Reset a click on the arrow, so a drag makes one
// change, not one per frame.
enum class UVTransformControlResult
{
    Idle,
    Editing,
    Committed,
    Reset
};

// `canReset`: the slot has its own value (the arrow shows). `inherited` names what the arrow returns to, for its tooltip.
UVTransformControlResult DrawUVTransformControls(const char* id, UVTransform& draft, bool canReset, const char* inherited,
    float labelWidth);
