#pragma once

#include <d3d12.h>

// Scene depth is reversed: 1 at the near plane, 0 at the far plane and where nothing was drawn (assets/Shaders/SceneDepth.hlsli has
// the shader half, Matrix4::ReversedPerspective the projection). A float depth buffer is finest near 0, so this spreads its
// resolution evenly over distance. Shadow maps and the material preview have their own cameras and keep the ordinary convention.
namespace SceneDepth
{
inline constexpr float Near = 1.0f;
inline constexpr float Far = 0.0f;

// Depth tests for pipelines that draw with a scene camera.
inline constexpr D3D12_COMPARISON_FUNC Nearer = D3D12_COMPARISON_FUNC_GREATER;
inline constexpr D3D12_COMPARISON_FUNC NearerOrEqual = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
}
