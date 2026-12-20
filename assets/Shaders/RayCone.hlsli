#ifndef ENGINE_RAY_CONE
#define ENGINE_RAY_CONE

#include "SceneDepth.hlsli"

// Memory phase D (decision MS5): ray cones for the texture level of every material read at a ray hit (Akenine-Moller et al.,
// "Texture Level of Detail Strategies for Real-Time Ray Tracing", Ray Tracing Gems 2019, and "Improved Shader and Texture Level
// of Detail Using Ray Cones", JCGT 2021). A cone is a width at the ray's origin and a spread angle; at a hit its width is
// width + spread * t. The texture level is log2 of the cone's width in UV (its world width over the hit triangle's world length
// per UV, widened by the hit's obliquity), plus log2 of the texture's size.
//
// Every read takes logFootprint, log2 of that width in UV, as the raster's layer maps already do (MaterialLayerMapTexel).
// RAY_CONE_LEVEL_ZERO reads level 0: the Reference path tracer, rays without a cone, and every read when the shaders are
// compiled with RAY_CONE_LOD_OFF (ENGINE_RAY_CONE_LOD=0, the A/B switch).
//
// Spread rules (per vertex, from the surface alone, so a path's capture and every replay of it see the same cones):
//   primary   the camera pixel's angle (PathTraceCameraPixelAngle), width = that angle times the camera distance;
//   scatter   + 2 k w for the hit's curvature k (1/m, from its triangle's vertex normals) over the cone's width w there,
//             + RAY_CONE_ROUGHNESS_SPREAD times the surface's GGX alpha (1 for a diffuse-only surface, 0 for a mirror).
// Shadow and visibility rays keep the cone of the vertex they leave (its width, its incoming spread).

// The logFootprint that reads texture level 0 (equal to MATERIAL_LAYER_MAP_LEVEL_ZERO).
static const float RAY_CONE_LEVEL_ZERO = -1000.0f;

// Radians of spread added per unit of GGX alpha at a scattering vertex. A rough lobe spreads its rays over about 2 alpha;
// half of that keeps the sample's own texture filter narrower than the lobe it averages over.
static const float RAY_CONE_ROUGHNESS_SPREAD = 0.5f;

// The spread a scattering vertex can add at most (a diffuse bounce adds RAY_CONE_ROUGHNESS_SPREAD), and the largest total.
static const float RAY_CONE_MAXIMUM_SPREAD = 1.5f;

struct RayCone
{
    // World width at the ray's origin (metres); negative: no cone (level 0).
    float width;
    // Spread angle (radians); negative for a cone a concave mirror focuses.
    float spread;
};

RayCone RayConeNone()
{
    RayCone cone;
    cone.width = -1.0f;
    cone.spread = 0.0f;
    return cone;
}

bool RayConeValid(RayCone cone)
{
#if defined(RAY_CONE_LOD_OFF)
    return false;
#else
    return cone.width >= 0.0f && isfinite(cone.width) && isfinite(cone.spread);
#endif
}

// A camera ray's cone at the surface it reaches after distance: the pixel's angle and its width there.
RayCone RayConeFromCamera(float distance, float pixelAngle)
{
    RayCone cone;
    cone.width = max(distance * pixelAngle, 0.0f);
    cone.spread = pixelAngle;
    return cone;
}

// The angular size of one camera pixel toward a direction (radians), as PathTraceCameraPixelAngle measures it: the pixel at the
// view axis (two pixel-centre rays through the inverse view-projection, world or camera-relative), times cos^2 of the
// direction's angle from the axis.
float RayConeCameraPixelAngle(float4x4 inverseViewProjection, uint2 resolution, float3 direction)
{
    const float2 step = 2.0f / float2(max(resolution, uint2(1u, 1u)));
    const float4 axisNear = mul(inverseViewProjection, float4(0.0f, 0.0f, SCENE_DEPTH_NEAR, 1.0f));
    const float4 axisFar = mul(inverseViewProjection, float4(0.0f, 0.0f, SCENE_DEPTH_FAR, 1.0f));
    const float4 nextFar = mul(inverseViewProjection, float4(0.0f, step.y, SCENE_DEPTH_FAR, 1.0f));
    const float3 origin = axisNear.xyz / axisNear.w;
    const float3 axis = normalize(axisFar.xyz / axisFar.w - origin);
    const float3 next = normalize(nextFar.xyz / nextFar.w - origin);
    const float cosAxis = saturate(dot(normalize(direction), axis));
    return length(next - axis) * cosAxis * cosAxis;
}

// A raster primary point's cone (cameraRelativePoint: the point minus the camera position), its pixel angle scaled by the
// frame's texture mip bias (DLSS/RR: the raster's reads are that much sharper).
RayCone RayConeRasterPrimary(float4x4 inverseCameraRelativeViewProjection, uint2 resolution, float3 cameraRelativePoint,
    float mipBias)
{
    const float distance = length(cameraRelativePoint);

    if(!(distance > 0.0f) || !isfinite(distance))
    {
        return RayConeNone();
    }

    return RayConeFromCamera(distance, RayConeCameraPixelAngle(inverseCameraRelativeViewProjection, resolution,
        cameraRelativePoint / distance) * exp2(mipBias));
}

// The cone's width t along its ray (0 where a focusing cone would cross itself).
float RayConeWidthAt(RayCone cone, float t)
{
    return max(cone.width + cone.spread * t, 0.0f);
}

// The cone a vertex t along this cone's ray sends on: its width there, and the spread the surface adds (curvature k from
// RayConeTriangleCurvature, alpha the surface's GGX alpha as RayConeSurfaceAlpha gives it).
RayCone RayConeScatter(RayCone cone, float t, float curvature, float alpha)
{
    if(!RayConeValid(cone))
    {
        return cone;
    }

    RayCone scattered;
    scattered.width = RayConeWidthAt(cone, t);
    const float bend = clamp(2.0f * curvature * scattered.width, -RAY_CONE_MAXIMUM_SPREAD, RAY_CONE_MAXIMUM_SPREAD);
    const float rough = RAY_CONE_ROUGHNESS_SPREAD * saturate(isfinite(alpha) ? alpha : 1.0f);
    scattered.spread = clamp(cone.spread + bend + rough, -RAY_CONE_MAXIMUM_SPREAD, RAY_CONE_MAXIMUM_SPREAD);
    return scattered;
}

// The mean normal curvature of a triangle (1/m, positive where convex toward its normals) from its world positions and unit
// vertex normals: the average over its edges of the normals' change along the edge, d(n) . d(p) / |d(p)|^2. Flat-shaded
// triangles give 0.
float RayConeTriangleCurvature(float3 p0, float3 p1, float3 p2, float3 n0, float3 n1, float3 n2)
{
    const float3 e01 = p1 - p0;
    const float3 e12 = p2 - p1;
    const float3 e20 = p0 - p2;
    const float k01 = dot(n1 - n0, e01) / max(dot(e01, e01), 1.0e-20f);
    const float k12 = dot(n2 - n1, e12) / max(dot(e12, e12), 1.0e-20f);
    const float k20 = dot(n0 - n2, e20) / max(dot(e20, e20), 1.0e-20f);
    const float curvature = (k01 + k12 + k20) * (1.0f / 3.0f);
    return isfinite(curvature) ? curvature : 0.0f;
}

// log2 of a cone's footprint in UV at a hit: its width there (coneWidth), over the triangle's world length per UV
// (sqrt(worldArea / uvArea), in the material's transformed UV), widened by the hit's obliquity (cosine between the ray and
// the geometric normal). The obliquity widens by the footprint ellipse's geometric mean (1 / sqrt(cosine)), at most two levels
// below its long axis, as the raster's layer map footprint does (MaterialLayerMapFootprint).
float RayConeLogFootprint(float coneWidth, float uvArea, float worldArea, float cosine)
{
#if defined(RAY_CONE_LOD_OFF)
    return RAY_CONE_LEVEL_ZERO;
#else
    if(!(coneWidth > 0.0f) || !(uvArea > 0.0f) || !(worldArea > 0.0f) || !isfinite(coneWidth) || !isfinite(uvArea) ||
        !isfinite(worldArea))
    {
        return RAY_CONE_LEVEL_ZERO;
    }

    const float logCosine = log2(clamp(abs(cosine), 1.0e-4f, 1.0f));
    const float obliquity = max(-0.5f * logCosine, -logCosine - 2.0f);
    return log2(coneWidth) + 0.5f * log2(uvArea / worldArea) + obliquity;
#endif
}

// The logFootprint of a hit from its triangle: world edges, UV edges (already through MaterialUVVector), the ray's direction
// and the cone's width at the hit.
float RayConeTriangleLogFootprint(float coneWidth, float3 worldEdge1, float3 worldEdge2, float2 uvEdge1, float2 uvEdge2,
    float3 rayDirection)
{
    const float3 crossEdges = cross(worldEdge1, worldEdge2);
    const float worldArea = length(crossEdges);
    const float uvArea = abs(uvEdge1.x * uvEdge2.y - uvEdge1.y * uvEdge2.x);
    const float cosine = worldArea > 0.0f ? dot(crossEdges / worldArea, rayDirection) : 1.0f;
    return RayConeLogFootprint(coneWidth, uvArea, worldArea, cosine);
}

bool RayConeLevelZero(float logFootprint)
{
    return logFootprint <= RAY_CONE_LEVEL_ZERO + 1.0f;
}

// A texture's level for logFootprint: log2 of the footprint in texels of its larger side, at least 0.
float RayConeTextureLevel(uint width, uint height, float logFootprint)
{
    if(RayConeLevelZero(logFootprint))
    {
        return 0.0f;
    }

    const float level = logFootprint + log2(float(max(max(width, height), 1u)));
    return isfinite(level) ? max(level, 0.0f) : 0.0f;
}

float RayConeLevel(Texture2D<float4> texture, float logFootprint)
{
    if(RayConeLevelZero(logFootprint))
    {
        return 0.0f;
    }

    uint width;
    uint height;
    texture.GetDimensions(width, height);
    return RayConeTextureLevel(width, height, logFootprint);
}

// A material texture's texel at a hit, at the cone's level.
float4 RayConeSample(Texture2D<float4> texture, SamplerState textureSampler, float2 uv, float logFootprint)
{
    // The footprint as an isotropic UV gradient: the hardware picks the level from the texture's own size (the same level as
    // RayConeLevel, without a GetDimensions query); level 0 for RAY_CONE_LEVEL_ZERO (exp2 underflows to 0).
    const float footprint = RayConeLevelZero(logFootprint) ? 0.0f : exp2(logFootprint);
    return texture.SampleGrad(textureSampler, uv, float2(footprint, 0.0f), float2(0.0f, footprint));
}

// The hit's ray cone result as a payload carries it: logFootprint and the triangle's curvature, two halves of one uint.
uint RayConePackHit(float logFootprint, float curvature)
{
    const float footprint = RayConeLevelZero(logFootprint) ? RAY_CONE_LEVEL_ZERO : clamp(logFootprint, -60.0f, 60.0f);
    return f32tof16(footprint) | (f32tof16(clamp(isfinite(curvature) ? curvature : 0.0f, -60000.0f, 60000.0f)) << 16u);
}

float RayConeHitLogFootprint(uint packedHit)
{
    return f16tof32(packedHit & 0xFFFFu);
}

float RayConeHitCurvature(uint packedHit)
{
    return f16tof32(packedHit >> 16u);
}

// A hit without a cone: level 0, no curvature.
static const uint RAY_CONE_HIT_LEVEL_ZERO = 0x0000E3D0u;

// The cone of the radiance ray an inline trace or vertex rebuild is about to evaluate (PathTraceClosestHitBody.hlsli reads it).
// The caller sets it before the trace; none (level 0) unless it does. DXR closest-hit shaders never see a caller's value (each
// stage has its own statics), so the Reference's DXR rays always read level 0.
static RayCone g_pathTraceHitCone = { -1.0f, 0.0f };

// The cone the inline alpha tests (MaterialAlphaTestCandidate) measure candidates with, and mesh-light points (the emission a
// light sample reads): the ray being traced, or for a shadow ray or light sample the vertex it leaves (its width there, its
// incoming spread). None (level 0) unless the caller sets it.
static RayCone g_visibilityCone = { -1.0f, 0.0f };

#endif
