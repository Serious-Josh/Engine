#ifndef ENGINE_SCENE_DEPTH
#define ENGINE_SCENE_DEPTH

// Scene depth is reversed: 1 at the near plane, 0 at the far plane and where nothing was drawn (src/Renderer/SceneDepth.h has
// the C++ half). A float depth buffer is finest near 0, so this spreads its resolution evenly over distance; with 1 at the far
// plane, depths a few kilometres away could not be told apart. Shadow maps and the material preview have their own cameras and keep
// the ordinary convention (0 near, 1 far).
static const float SCENE_DEPTH_NEAR = 1.0f;
static const float SCENE_DEPTH_FAR = 0.0f;

// Whether a surface was drawn at this depth. False for the background and for anything that is not a depth (NaN, infinity).
bool SceneDepthIsSurface(float depth)
{
    return depth > SCENE_DEPTH_FAR && depth <= SCENE_DEPTH_NEAR;
}

// The distance along the camera's forward axis.
float SceneDepthToViewZ(float depth, float nearPlane, float farPlane)
{
    return nearPlane * farPlane / (nearPlane + depth * (farPlane - nearPlane));
}

#endif
