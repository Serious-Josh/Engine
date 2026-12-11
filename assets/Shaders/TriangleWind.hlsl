// Foliage wind: Triangle.hlsl for wind poses (Mesh::IsWindPose), whose vertices move on their own. The vertex shader passes
// each point's position a frame ago (ObjectConstants::windPreviousIndex) to the pixel shaders' motion vectors.
#define TRIANGLE_WIND
#include "Triangle.hlsl"
