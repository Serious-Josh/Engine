#ifndef ENGINE_PATH_TRACE_PRIMARY_SURFACE
#define ENGINE_PATH_TRACE_PRIMARY_SURFACE

// RTXPT.2 R2: the first path vertex reconstructed from the raster G-buffer instead of a camera ray.
// Consumed by the raster-primary mode (RTXPT.2 R3) and the R2 validation; the reference mode keeps its
// own camera-ray constructor.
//
// G-buffer encodings (Triangle.hlsl):
//   material         RGBA8 UNORM: base colour (clamped to [0, 1], 8-bit), final roughness
//   surface          RGBA16F: shading normal (normal-mapped, unflipped), material row (MaterialRowChannel.hlsli)
//   geometric normal RGBA16F: the triangle's face normal, oriented like the interpolated normal (as the
//                    reference path tracer builds it), with the pixel's lift scale as its length
//                    (PrimarySurfaceLift.hlsli; 1 on ordinary pixels), effective metalness (textured)
//   depth            D3D depth, near 0, far 1; 1 is background. A parallax occlusion mapping pixel stores
//                    the depth of the point the view ray meets on the relief, at or behind the triangle
// These encodings, and the parallax UV offset the G-buffer applies, are the known differences from an
// RT-primary hit. R3 measures them; nothing here hides them.

#include "SceneDepth.hlsli"
#include "PathTraceBSDF.hlsli"
#include "MaterialRowChannel.hlsli"
// The lift's constants, its distance before the scale and the stored scale's decode (PathTracePrimaryLiftScale).
#include "PrimarySurfaceLift.hlsli"

// The stored material row (MaterialRowChannel.hlsli) covers the whole material table. The renderer refuses the raster-primary
// mode for larger material tables (PathTraceRasterPrimaryMaximumMaterials); this check rejects anything else that is not a row.
static const uint PATH_TRACE_PRIMARY_MAXIMUM_MATERIALS = 4096u;

struct PathTraceGBufferSample
{
    float depth;
    float4 material;
    float4 surface;
    float4 geometricNormal;
};

struct PathTracePrimaryCamera
{
    // Inverse of projection * view with the view translation removed: the unprojection then yields the
    // offset from the camera, which keeps precision far from the world origin.
    float4x4 inverseCameraRelativeViewProjection;
    float3 cameraPosition;
    uint2 resolution;
};

struct PathTracePrimaryVertex
{
    PathTraceSurface surface;
    // World position, and the same point relative to the camera (the more precise of the two).
    float3 position;
    float3 cameraRelativePosition;
    uint materialIndex;
    // The distance PathTraceReconstructPrimaryVertex moved the point along the geometric normal (0 after a plain decode).
    float lift;
};

PathTraceGBufferSample PathTraceLoadGBuffer(uint2 pixel, Texture2D<float> depthTexture, Texture2D<float4> materialTexture,
    Texture2D<float4> surfaceTexture, Texture2D<float4> geometricNormalTexture)
{
    PathTraceGBufferSample gBuffer;
    gBuffer.depth = depthTexture.Load(int3(pixel, 0));
    gBuffer.material = materialTexture.Load(int3(pixel, 0));
    gBuffer.surface = surfaceTexture.Load(int3(pixel, 0));
    gBuffer.geometricNormal = geometricNormalTexture.Load(int3(pixel, 0));
    return gBuffer;
}

// The pixel centre's point on the G-buffer surface, relative to the camera. The raster pass rasterizes at
// pixel centres, so the reconstruction uses the same NDC convention as PathTraceCameraRay at jitter 0.5.
float3 PathTraceUnprojectCameraRelative(uint2 pixel, float depth, PathTracePrimaryCamera camera)
{
    float2 uv = (float2(pixel) + 0.5f) / float2(camera.resolution);
    float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    float4 relative = mul(camera.inverseCameraRelativeViewProjection, float4(ndc, depth, 1.0f));
    return relative.xyz / relative.w;
}

// How far a decoded point is lifted along its geometric normal, before the lift scale (PrimarySurfaceLiftDistance, with
// this camera).
float PathTracePrimarySurfaceLift(uint2 pixel, float depth, float3 cameraRelativePosition, float3 geometricNormal,
    PathTracePrimaryCamera camera)
{
    return PrimarySurfaceLiftDistance(pixel, camera.resolution, depth, cameraRelativePosition, geometricNormal,
        camera.inverseCameraRelativeViewProjection[3]);
}

// For the G-buffer pass (Triangle.hlsl): the lift scale of a pixel, 1 unless the lift above cannot clear the surface.
//
// The case it exists for is a triangle that reaches kilometres from the camera and passes under or behind it, such as a
// ground plane built from two 60 km triangles. Its far vertices' clip-space z and w are both about their distance, and
// float32 keeps them only to 2 mm at 30 km, while the depth of everything near the camera hangs on their difference
// from the near plane's 0.1 m. The rasterized plane therefore sits a constant few millimetres off the real one (6.5 mm
// below it in the scene that showed this), at every distance, so every ray from a nearer point than 33 m started under
// the ground and hit it. No property of the pixel bounds that error, but the pass can measure it: this function repeats
// the path tracer's decode of the depth the pixel is about to store and compares it with the surface point itself.
//
// surfacePosition must be that point with the precision the ray-traced surface has: the interpolated object-space
// position put through the model matrix. (The interpolated world position is not: it is interpolated between vertices
// already rounded at their distance.) geometricNormal is the unit normal the pass stores.
//
// The scale leaves the lifted point at least half the unscaled lift above the surface. Ordinary pixels are never more
// than a quarter of it below (the 5e-5 above), so they keep scale 1 and their stored normal is unchanged.
float PathTracePrimaryRasterLiftScale(uint2 pixel, float depth, float3 surfacePosition, float3 geometricNormal,
    PathTracePrimaryCamera camera)
{
    const float3 cameraRelativePosition = PathTraceUnprojectCameraRelative(pixel, depth, camera);

    if(!all(isfinite(cameraRelativePosition)) || !(dot(cameraRelativePosition, cameraRelativePosition) > 0.0f))
    {
        return 1.0f;
    }

    // Facing the viewer, as the decode turns it.
    const float3 facingNormal = dot(geometricNormal, cameraRelativePosition) > 0.0f ? -geometricNormal : geometricNormal;
    const float height = dot(facingNormal, cameraRelativePosition - (surfacePosition - camera.cameraPosition));
    const float lift = PathTracePrimarySurfaceLift(pixel, depth, cameraRelativePosition, facingNormal, camera);
    const float requiredLift = 0.5f * lift - height;

    // Also the answer for a non-finite measurement.
    if(!(requiredLift > lift))
    {
        return 1.0f;
    }

    return min(exp2(ceil(log2(requiredLift / lift))), PATH_TRACE_PRIMARY_MAXIMUM_LIFT_SCALE);
}

// For the G-buffer pass's relief pixels: a parallax occlusion mapping pixel whose depth is the point where the view ray
// meets the relief, below the mesh. Every ray from that point would hit the mesh's own triangle, so the pixel's lift
// must bring it back to the mesh surface: the same measurement as PathTracePrimaryRasterLiftScale on the depth the pixel
// is about to store, with two differences.
//
// The scale is not rounded up to a power of two. The gap is centimetres against a lift of a fraction of a millimetre,
// and an origin lifted up to twice too far would float above the surface, where it loses contact shadows and leaks
// light. The stored length keeps the scale to a fraction of a percent (PATH_TRACE_PRIMARY_RELIEF_LIFT_HEADROOM).
//
// The gap is measured against the triangle's own plane (planeNormal, facing either way), not the plane of the
// interpolated normal: the stored normal is the interpolated one, and on a curved mesh the point under a tilted face
// would otherwise stay a few millimetres under it. The lift still runs along the stored normal, so it is divided by
// what that normal climbs against the plane. A plane normal that is unusable (a degenerate derivative) or nearly at
// right angles to the stored normal gives way to the stored normal.
//
// The lifted point ends at least half the unscaled lift above the triangle, as an ordinary pixel's does.
float PathTracePrimaryReliefLiftScale(uint2 pixel, float depth, float3 surfacePosition, float3 geometricNormal,
    float3 planeNormal, PathTracePrimaryCamera camera)
{
    const float3 cameraRelativePosition = PathTraceUnprojectCameraRelative(pixel, depth, camera);

    if(!all(isfinite(cameraRelativePosition)) || !(dot(cameraRelativePosition, cameraRelativePosition) > 0.0f))
    {
        return 1.0f;
    }

    // Facing the viewer, as the decode turns it.
    const float3 facingNormal = dot(geometricNormal, cameraRelativePosition) > 0.0f ? -geometricNormal : geometricNormal;
    float3 facingPlaneNormal = facingNormal;
    const float planeLengthSquared = dot(planeNormal, planeNormal);

    if(planeLengthSquared > 0.0f && isfinite(planeLengthSquared))
    {
        const float3 unitPlaneNormal = planeNormal * rsqrt(planeLengthSquared);
        const float3 candidate = dot(unitPlaneNormal, cameraRelativePosition) > 0.0f ? -unitPlaneNormal : unitPlaneNormal;

        if(dot(candidate, facingNormal) > 0.25f)
        {
            facingPlaneNormal = candidate;
        }
    }

    const float height = dot(facingPlaneNormal, cameraRelativePosition - (surfacePosition - camera.cameraPosition));
    const float lift = PathTracePrimarySurfaceLift(pixel, depth, cameraRelativePosition, facingNormal, camera);
    const float requiredLift = (0.5f * lift - height) / dot(facingPlaneNormal, facingNormal);

    // Also the answer for a non-finite measurement.
    if(!(requiredLift > lift))
    {
        return 1.0f;
    }

    return clamp(requiredLift / lift * PATH_TRACE_PRIMARY_RELIEF_LIFT_HEADROOM,
        PATH_TRACE_PRIMARY_MINIMUM_RELIEF_LIFT_SCALE, PATH_TRACE_PRIMARY_MAXIMUM_LIFT_SCALE);
}

// Decodes the G-buffer into a surface without PathTraceFinalizeSurface (which applies the BSDF's own
// conventions, such as the horizon correction), so the decoding can be validated on its own. Returns
// false for background pixels and for any sample that cannot be a valid surface (non-finite data, a
// material index that is not exact or not in the table, a model the BSDF does not support).
#if defined(PATH_TRACE_TRANSMISSION)
// P-03: opted-in glass as a raster primary: its transmission share replaces the diffuse base (OpenPBR's dielectric base), so
// the surface's own lobes keep the reflection and (1 - share) of the diffuse; the bounce kernel samples the transmission.
float PathTraceGlassTransmissionShare(GPUMaterial material)
{
    if((material.opacityFlags & (GPU_MATERIAL_OPACITY_PATH_TRACED | GPU_MATERIAL_OPACITY_FORWARD)) !=
        (GPU_MATERIAL_OPACITY_PATH_TRACED | GPU_MATERIAL_OPACITY_FORWARD))
    {
        return 0.0f;
    }

    return saturate(material.transmissionWeight) * (1.0f - saturate(material.metallic)) * saturate(material.geometryOpacity);
}

float PathTraceGlassDiffuseScale(GPUMaterial material)
{
    return 1.0f - PathTraceGlassTransmissionShare(material);
}
#endif

bool PathTraceDecodePrimaryVertex(uint2 pixel, PathTraceGBufferSample gBuffer, PathTracePrimaryCamera camera,
    StructuredBuffer<GPUMaterial> materials, uint materialTableIndex, uint materialAverageTableIndex,
    uint materialTableCosineMapping, out PathTracePrimaryVertex vertex)
{
    vertex = (PathTracePrimaryVertex)0;

    if(!SceneDepthIsSurface(gBuffer.depth))
    {
        return false;
    }

    // Material index: a stored row in [0, min(material count, 4096)).
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);
    const uint storedRow = MaterialRowDecode(gBuffer.surface.w);

    if(storedRow >= PATH_TRACE_PRIMARY_MAXIMUM_MATERIALS || storedRow >= materialCount)
    {
        return false;
    }

    vertex.materialIndex = storedRow;
    GPUMaterial material = materials[vertex.materialIndex];

    // Position: unprojected relative to the camera, then placed in the world.
    vertex.cameraRelativePosition = PathTraceUnprojectCameraRelative(pixel, gBuffer.depth, camera);
    vertex.position = camera.cameraPosition + vertex.cameraRelativePosition;
    float distanceSquared = dot(vertex.cameraRelativePosition, vertex.cameraRelativePosition);

    if(!all(isfinite(vertex.cameraRelativePosition)) || !(distanceSquared > 0.0f))
    {
        return false;
    }

    PathTraceSurface surface = (PathTraceSurface)0;
    surface.view = -vertex.cameraRelativePosition * rsqrt(distanceSquared);

    // Normals: both encoded unit-length; renormalize after the fp16 round trip.
    float shadingLengthSquared = dot(gBuffer.surface.xyz, gBuffer.surface.xyz);
    float geometricLengthSquared = dot(gBuffer.geometricNormal.xyz, gBuffer.geometricNormal.xyz);

    if(!(shadingLengthSquared > 1.0e-8f) || !isfinite(shadingLengthSquared) ||
        !(geometricLengthSquared > 1.0e-8f) || !isfinite(geometricLengthSquared))
    {
        return false;
    }

    surface.normal = gBuffer.surface.xyz * rsqrt(shadingLengthSquared);
    surface.geometricNormal = gBuffer.geometricNormal.xyz * rsqrt(geometricLengthSquared);

    // Surfaces are two-sided, exactly as PathTraceBuildSurface: face both normals towards the viewer.
    if(dot(surface.geometricNormal, surface.view) < 0.0f)
    {
        surface.geometricNormal = -surface.geometricNormal;
        surface.normal = -surface.normal;
    }

    // Material: the G-buffer already holds the textured base colour, roughness and metalness, so the textures are not
    // sampled again.
    material.roughness = gBuffer.material.w;
    material.metallic = gBuffer.geometricNormal.w;

#ifdef PATH_TRACE_PRIMARY_HAS_OCCLUSION
    // The opt-in path-traced AO from the G-buffer's material AO (the includer's PathTracePrimaryOcclusion). A previous
    // frame's surface reads the current frame's AO (the G-buffer history keeps no motion target).
    if((material.lobeFlags & GPU_MATERIAL_PATH_TRACED_AO) != 0u)
    {
        OpenPBRApplyOcclusion(material, PathTracePrimaryOcclusion(pixel));
    }
#endif

    // OpenPBR: a coat's smooth normal is the G-buffer's interpolated normal. The G-buffer has no tangent, so an
    // anisotropic pixel gets it from one camera ray where the includer provides PathTracePrimaryTangent; otherwise
    // anisotropy is off at the raster primary (it always applies at ray-traced hits).
    surface.packedSmoothNormal = (material.lobeFlags & GPU_MATERIAL_LOBE_COAT) != 0u ?
        OpenPBRPackUnitVector(surface.geometricNormal) : OPENPBR_PACKED_VECTOR_NONE;
    surface.packedTangent = OPENPBR_PACKED_VECTOR_NONE;

#ifdef PATH_TRACE_PRIMARY_HAS_TANGENT
    if((material.lobeFlags & GPU_MATERIAL_LOBE_ANISOTROPY) != 0u)
    {
        surface.packedTangent = PathTracePrimaryTangent(pixel, camera.cameraPosition, vertex.position,
            vertex.materialIndex);
    }
#endif

    surface.material = material;
    surface.baseColor = gBuffer.material.rgb;
#if defined(PATH_TRACE_TRANSMISSION)
    surface.baseColor *= PathTraceGlassDiffuseScale(material);
#endif

    // P-13: the G-buffer keeps only the front colour; the transmitted albedo is recovered from it.
    if(MaterialIsTranslucent(material))
    {
        surface.material.subsurfaceTransmission = MaterialSubsurfaceTransmissionFromFront(material, surface.baseColor);
    }
    surface.materialTableIndex = materialTableIndex;
    surface.materialAverageTableIndex = materialAverageTableIndex;
    surface.materialTableCosineMapping = materialTableCosineMapping;

    if(!all(isfinite(surface.baseColor)) || !isfinite(material.roughness) || !isfinite(material.metallic))
    {
        return false;
    }

    vertex.surface = surface;
    return true;
}

// A decoded primary vertex lifted off the surface and finalized.
bool PathTraceFinishPrimaryVertex(uint2 pixel, PathTraceGBufferSample gBuffer, PathTracePrimaryCamera camera,
    inout PathTracePrimaryVertex vertex)
{
    float lift = PathTracePrimarySurfaceLift(pixel, gBuffer.depth, vertex.cameraRelativePosition,
        vertex.surface.geometricNormal, camera) * PathTracePrimaryLiftScale(gBuffer.geometricNormal.xyz);
    vertex.lift = lift;
    vertex.surface.rayBackLift = 2.0f * lift;
    vertex.cameraRelativePosition += vertex.surface.geometricNormal * lift;
    vertex.position = camera.cameraPosition + vertex.cameraRelativePosition;
    return PathTraceFinalizeSurface(vertex.surface);
}

// The primary vertex the raster-primary mode shades: decoded, lifted off the surface (PathTracePrimarySurfaceLift times
// the pixel's stored lift scale), then finalized exactly as PathTraceBuildSurface finalizes an RT hit.
bool PathTraceReconstructPrimaryVertex(uint2 pixel, PathTraceGBufferSample gBuffer, PathTracePrimaryCamera camera,
    StructuredBuffer<GPUMaterial> materials, uint materialTableIndex, uint materialAverageTableIndex,
    uint materialTableCosineMapping, out PathTracePrimaryVertex vertex)
{
    if(!PathTraceDecodePrimaryVertex(pixel, gBuffer, camera, materials, materialTableIndex, materialAverageTableIndex,
        materialTableCosineMapping, vertex))
    {
        return false;
    }

#ifdef PATH_TRACE_PRIMARY_HAS_LAYER_MAPS
    // The material's layer maps (the includer's PathTracePrimaryLayerMaps). The occlusion the decode applied stays applied:
    // the specular weight and the dielectric F0 are both linear in it.
    [branch]
    if(MaterialHasLayerMaps(vertex.surface.material.lobeFlags))
    {
        PathTracePrimaryLayerMaps(pixel, materials, vertex.materialIndex, gBuffer.material.rgb, vertex.surface.material);
    }
#endif

#ifdef PATH_TRACE_PRIMARY_HAS_VERTEX_COLOR
    // The material's vertex colour routes the G-buffer does not hold (the includer's PathTracePrimaryVertexColor).
    [branch]
    if((vertex.surface.material.lobeFlags & GPU_MATERIAL_VERTEX_COLOR_LOBES) != 0u)
    {
        PathTracePrimaryVertexColor(pixel, materials, vertex.materialIndex, vertex.surface.material);
    }
#endif

#ifdef PATH_TRACE_PRIMARY_HAS_DECAL_EXTRAS
    // Decal phase P2: the decal specular weight the G-buffer does not hold (the includer's PathTracePrimaryDecalExtras).
    PathTracePrimaryDecalExtras(pixel, vertex.surface.material);
#endif

    return PathTraceFinishPrimaryVertex(pixel, gBuffer, camera, vertex);
}

#endif
