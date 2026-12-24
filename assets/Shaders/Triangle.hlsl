#include "MaterialLighting.hlsli"
#include "SurfaceDetail.hlsli"
#include "SurfaceDetailSilhouette.hlsli"
#include "PsrEligibility.hlsli"
#include "MaterialVertexColor.hlsli"
#include "MeshLevelBlend.hlsli"
#include "VertexPacking.hlsli"
#include "MipFeedback.hlsli"
#include "MaterialRowChannel.hlsli"

#ifdef TRIANGLE_DISPLACEMENT
// DisplacementMesh.hlsl: a displaced pixel's residual parallax march.
SurfaceDetailResult TriangleResidualResolve(GPUMaterial material, float2 uv, float2 uvDx, float2 uvDy, float3 positionDx,
    float3 positionDy, float3 normal, float4 tangent, float3 viewDirection, float referenceHeight);
// DisplacementEvaluate.hlsli: the geometric normal a displaced pixel stores.
float3 DisplacementPixelGeometricNormal(float3 basePositionDx, float3 basePositionDy, float3 interpolatedNormal);
// DisplacementMesh.hlsl: whether a displaced pixel's view ray leaves the surface before it meets the relief (silhouettes).
bool DisplacementResidualExits(GPUMaterial material, uint primitiveID, uint edgeFlags, SurfaceDetailResult residual,
    float2 uv, float2 uvDx, float2 uvDy, float3 positionDx, float3 positionDy, float3 normal, float3 normalDx, float3 normalDy,
    float4 tangent, float3 viewDirection, float referenceHeight);
#endif

// The pixel shaders' per-primitive inputs: SV_PrimitiveID and, for displaced draws (DisplacementMesh.hlsl's
// DisplacementPrimitive), the base triangle's edge flags, which the silhouette test reads (DisplacementResidualExits).
#ifdef TRIANGLE_DISPLACEMENT
static uint triangleDisplacementEdges = 0u;
#define TRIANGLE_PRIMITIVE_INPUTS uint primitiveID : SV_PrimitiveID, uint displacementEdges : DISPLACEMENT_EDGES
#define TRIANGLE_SET_PRIMITIVE_INPUTS triangleDisplacementEdges = displacementEdges;
#else
#define TRIANGLE_PRIMITIVE_INPUTS uint primitiveID : SV_PrimitiveID
#define TRIANGLE_SET_PRIMITIVE_INPUTS
#endif

struct VSInput
{
    float3 position : POSITION;
    uint normal : NORMAL;
    float2 uv : TEXCOORD;
    uint tangent : TANGENT;
};

struct VSOutput
{
    // A pixel shader with a conservative depth output (PSMainParallax) must read the position with this interpolation.
    // The targets have one sample at the pixel centre, where it is the same value as the default.
    linear noperspective centroid float4 position : SV_POSITION;
    float3 worldNormal : NORMAL;
    float2 uv : TEXCOORD;
    float4 worldTangent : TEXCOORD1;
    // The mesh's own position. The pixel shaders derive the world position and the motion inputs from it
    // (GetWorldPosition, GetMotionInputs), which keeps the vertex output small; transformed per pixel, it also keeps the
    // surface's precision on triangles kilometres long (PathTracePrimaryRasterLiftScale).
    float3 objectPosition : TEXCOORD2;
    // The mesh's vertex color as stored, white without one or where the material does not use it.
    float4 vertexColor : TEXCOORD3;
#ifdef TRIANGLE_DISPLACEMENT
    // Close-range displacement (DisplacementMesh.hlsl): objectPosition is the drawn (displaced, geomorphed) point. These
    // are the same point a frame ago (its own geomorph weight then), the base mesh point it was displaced from (the
    // parallax march's surface frame) and the relief height it represents (the residual march starts there).
    float3 previousObjectPosition : TEXCOORD4;
    float3 baseObjectPosition : TEXCOORD5;
    float referenceHeight : TEXCOORD6;
#elif defined(TRIANGLE_WIND)
    // Foliage wind (TriangleWind.hlsl): a wind pose's point a frame ago, for its motion vector (the pose moves on its own).
    float3 previousObjectPosition : TEXCOORD4;
#endif
};

struct PSOutput
{
    float4 material : SV_Target0;
    float4 surface : SV_Target1;
    float4 motion : SV_Target2;
    float4 geometricNormal : SV_Target3;
    // P5D.2A raster identity (GBuffer::IdentityFormat): (TLAS InstanceID + 1, TLAS primitive), or all ones when this
    // draw has no exact TLAS mapping.
    uint2 identity : SV_Target4;
#if !defined(MIP_STREAMING_OFF)
    // Memory expansion phase E (GBuffer::MipFootprintFormat): the material footprint, log2 of its UV width.
    float mipFootprint : SV_Target5;
#endif
};

// PSMainParallax's outputs: the same targets, and the depth of the point the view ray meets on the relief. The semantic
// promises a depth at or behind the triangle's, so the early depth test still rejects hidden fragments.
struct PSParallaxOutput
{
    PSOutput targets;
    float depth : SV_DepthLessEqual;
};

// What a pixel's motion vector is made from: the clip positions of its point now (without jitter) and a frame ago, and
// the view depths of both.
struct MotionInputs
{
    float4 currentClipPosition;
    float4 previousClipPosition;
    float2 viewDepths;
};

cbuffer MaterialConstants : register(b0)
{
    uint textureIndex;
    float roughness;
    uint materialIndex;
    uint materialBufferIndex;

    float3 baseColor;
    uint roughnessTextureIndex;
    // Unused (retired displacement prototype); kept so the root constant layout is unchanged.
    uint displacementLODDescriptorIndex;
    uint rasterInstance;
    uint rasterPrimitiveBase;
#ifdef TRIANGLE_MESH_SHADERS
    // Whether the first culling pass drew this object.
    uint clusterObjectDrawn;
#endif
#ifdef TRIANGLE_DISPLACEMENT
    // The draw's record in the frame's displaced draws (DisplacementDraw).
    uint displacementDraw;
#endif
}

cbuffer CameraConstants : register(b1)
{
    // Rasterization (jittered while UPSCALING.2B camera jitter is active).
    row_major float4x4 viewProjection;
    row_major float4x4 previousViewProjection;
    row_major float4x4 view;
    row_major float4x4 previousView;
    // Motion vectors exclude jitter: the current clip position uses this, never viewProjection.
    row_major float4x4 unjitteredViewProjection;
    // UPSCALING.3D: material texture mip bias, non-zero only while DLSS reconstructs the frame (0 keeps Sample).
    float textureMipBias;
    // PSR.2: non-zero only on Path Tracing frames with in-place replacement enabled: identity.x bit 31 marks
    // PSR-eligible mirrors (PsrEligibility.hlsli).
    uint psrEligibility;
    // The camera the lift scales are measured with (PrimarySurfaceLift.hlsli), which is the path tracer's camera for the
    // decode the eligibility evaluates. Set on every frame.
    uint2 psrResolution;
    row_major float4x4 psrInverseCameraRelativeViewProjection;
    float3 psrCameraPosition;
    // Non-zero on Path Tracing frames with a raster primary: every pixel's geometric normal is stored with its lift scale
    // as its length. (A relief pixel of PSMainParallax stores its scale on every frame.)
    uint primarySurfaceLiftScale;
    // Silhouette parallax occlusion mapping: the ray tracing instance records, or 0xFFFFFFFF
    // (SurfaceDetailSilhouette.hlsli).
    uint instanceDataIndex;
    // Debug panel "Masked distant cutout" (session only): 0 each material's own setting, else every masked material uses
    // mode - 1 (MaterialDistantCutout: 0 dithered, 1 dithered late, 2 fixed).
    uint maskedDistantCutoutOverride;
    uint2 cameraPadding;
}

cbuffer ObjectConstants : register(b2)
{
    row_major float4x4 model;
    row_major float4x4 previousModel;
    row_major float4x4 normalMatrix;
    // Threads: a Thread Set cell's minimum-width buffer (four floats per vertex: unit direction out from the tube's centre
    // line, then the radius), or 0xFFFFFFFF for every other mesh.
    uint threadWideningIndex;
    // Vertex colors: the draw's RGBA8 color stream, one dword per vertex, or 0xFFFFFFFF for white.
    uint vertexColorIndex;
    // Levels of detail (MeshLevelBlend.hlsli): the drawn level's morph, or 0xFFFFFFFF, and how far it has turned into the next
    // coarser one.
    uint levelMorphIndex;
    float levelBlend;
    // Mesh shaders (TriangleMesh.hlsl): the mesh's clusters and vertices, and the draw's clusters.
    uint clusterBufferIndex;
    uint vertexBufferIndex;
    uint firstCluster;
    uint clusterCount;
    // Foliage wind (TriangleWind.hlsl): a wind pose's positions a frame ago (three floats per vertex), or 0xFFFFFFFF.
    uint windPreviousIndex;
}

SamplerState sampler0 : register(s0);

float3 GetCameraWorldPosition()
{
    // The bound view matrix is a rigid world-to-camera transform.
    float3 translation = float3(view[0][3], view[1][3], view[2][3]);
    float3 cameraWorld = -mul(transpose((float3x3)view), translation);

    return cameraWorld;
}

bool TryGetWorldViewDirection(
    float3 worldPosition,
    out float3 worldViewDirection)
{
    worldViewDirection = float3(0.0f, 0.0f, 0.0f);
    float3 cameraWorld = GetCameraWorldPosition();

    if(!all(isfinite(worldPosition)) || !all(isfinite(cameraWorld)))
    {
        return false;
    }

    float3 direction = cameraWorld - worldPosition;
    float lengthSquared = dot(direction, direction);

    if(!all(isfinite(direction)) || !isfinite(lengthSquared) || lengthSquared <= 1.0e-8f)
    {
        return false;
    }

    worldViewDirection = direction * rsqrt(lengthSquared);

    return true;
}

// Threads (design §6, T7 A): a thread never draws thinner than about one render pixel, so distant cables read as stable
// lines instead of breaking up under the jittered samples. The vertex moves out from the tube's centre line until the tube
// is that wide where it stands; near threads are untouched. Ray tracing keeps the true radius (the primary-surface lift
// covers the small raster and ray traced mismatch).
static const float ThreadMinimumPixels = 1.0f;

float3 WidenThreadVertex(float3 objectPosition, uint vertexId)
{
    ByteAddressBuffer widening = ResourceDescriptorHeap[threadWideningIndex];
    const float4 record = asfloat(widening.Load4(vertexId * 16u));
    const float radius = record.w;
    const float4 worldPosition = mul(model, float4(objectPosition, 1.0f));
    const float depth = mul(unjitteredViewProjection, worldPosition).w;
    // One pixel's size in world units at this depth: 2 * depth / (focal * rows). The focal scale is the projection's
    // [1][1], the length of the view projection's second row (the view is a rotation).
    const float focal = length(unjitteredViewProjection[1].xyz);
    const float scale = length(float3(model[0][0], model[1][0], model[2][0]));

    if(!(depth > 0.0f) || !(focal > 0.0f) || !(scale > 0.0f) || psrResolution.y == 0u || !(radius > 0.0f))
    {
        return objectPosition;
    }

    const float pixel = 2.0f * depth / (focal * (float)psrResolution.y);
    const float extra = max(0.5f * ThreadMinimumPixels * pixel - radius * scale, 0.0f) / scale;
    return objectPosition + record.xyz * extra;
}

VSOutput TransformVertex(VSInput input, uint vertexId)
{
    VSOutput output;

#ifdef TRIANGLE_WIND
    // Before the widening: a thread cell's pose widens after the wind moved it, and the motion is the wind's alone.
    const float3 posePosition = input.position;
#endif

    if(threadWideningIndex != 0xFFFFFFFFu)
    {
        input.position = WidenThreadVertex(input.position, vertexId);
    }

    // Ray tracing keeps the level's own leaves: a leaf shrinks and grows in its own plane, so its surface stays where it is.
    input.position = MeshLevelMorph(input.position, vertexId, levelMorphIndex, levelBlend);

    // Precise: passes that draw a surface again need its exact depth, and the vertex and the mesh shader may both draw it.
    precise const float4 worldPosition = mul(model, float4(input.position, 1.0f));
    precise const float4 clipPosition = mul(viewProjection, worldPosition);
    output.position = clipPosition;

    const float4 tangent = DecodeVertexTangent(input.tangent);
    output.objectPosition = input.position;
    output.worldNormal = mul((float3x3)normalMatrix, DecodeVertexNormal(input.normal));
    // Tangents are surface directions; only normals use the inverse transpose.
    float modelOrientation = determinant((float3x3)model) < 0.0f ? -1.0f : 1.0f;
    output.worldTangent = float4(
        mul((float3x3)model, tangent.xyz),
        tangent.w * modelOrientation
    );

    // The material's texture coordinate transform (MaterialUV), applied per vertex: every pixel shader here (the G-buffer
    // variants with parallax and the alpha test, and the emission pass) samples, differentiates and marches in the
    // transformed UV space. The identity passes the mesh UV through unchanged, so the pixel shaders are as before.
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    output.uv = MaterialUV(materials[materialIndex], input.uv);

    output.vertexColor = float4(1.0f, 1.0f, 1.0f, 1.0f);

#ifdef TRIANGLE_WIND
    // The pose's morph moves its leaf centres with the leaves, so the morph is a translation of the pose's own motion: the
    // morphed point a frame ago is this one less what the pose moved since.
    output.previousObjectPosition = input.position;

    if(windPreviousIndex != 0xFFFFFFFFu)
    {
        ByteAddressBuffer previousPositions = ResourceDescriptorHeap[windPreviousIndex];
        output.previousObjectPosition += asfloat(previousPositions.Load3(vertexId * 12u)) - posePosition;
    }
#endif

    if(vertexColorIndex != VERTEX_COLOR_NONE && (materials[materialIndex].lobeFlags & GPU_MATERIAL_VERTEX_COLOR) != 0u)
    {
        ByteAddressBuffer colors = ResourceDescriptorHeap[vertexColorIndex];
        output.vertexColor = VertexColorUnpack(colors.Load(vertexId * 4u));
    }

    return output;
}

VSOutput VSMain(VSInput input, uint vertexId : SV_VertexID)
{
    return TransformVertex(input, vertexId);
}

float3 GetWorldPosition(VSOutput input)
{
    return mul(model, float4(input.objectPosition, 1.0f)).xyz;
}

// The current and previous positions take the same steps through their matrices, so a still surface under a still camera
// has exactly no motion.
MotionInputs GetMotionInputs(VSOutput input)
{
    float4 worldPosition = mul(model, float4(input.objectPosition, 1.0f));
#if defined(TRIANGLE_DISPLACEMENT) || defined(TRIANGLE_WIND)
    // A displaced point moves with its own geomorph as well as with the object; a wind pose's with the wind.
    float4 previousWorldPosition = mul(previousModel, float4(input.previousObjectPosition, 1.0f));
#else
    float4 previousWorldPosition = mul(previousModel, float4(input.objectPosition, 1.0f));
#endif

    MotionInputs motionInputs;
    motionInputs.currentClipPosition = mul(unjitteredViewProjection, worldPosition);
    motionInputs.previousClipPosition = mul(previousViewProjection, previousWorldPosition);
    motionInputs.viewDepths = float2(mul(view, worldPosition).z, mul(previousView, previousWorldPosition).z);
    return motionInputs;
}

PathTracePrimaryCamera GetLiftCamera()
{
    PathTracePrimaryCamera camera;
    camera.inverseCameraRelativeViewProjection = psrInverseCameraRelativeViewProjection;
    camera.cameraPosition = psrCameraPosition;
    camera.resolution = psrResolution;
    return camera;
}

// The depth the rasterizer would store for a world point (the jittered viewProjection). Never in front of
// rasterizedDepth, which SV_DepthLessEqual promises, and never the background's.
float GetReliefDepth(float3 worldPosition, float rasterizedDepth)
{
    const float smallestSurfaceDepth = 1.0e-30f;
    float4 clipPosition = mul(viewProjection, float4(worldPosition, 1.0f));
    float depth = clipPosition.z / clipPosition.w;

    if(!isfinite(depth))
    {
        return rasterizedDepth;
    }

    return min(max(depth, smallestSurfaceDepth), rasterizedDepth);
}

// The motion inputs of the point worldOffset away from the rasterized one (the visible point of a relief). The offset
// goes back to object space (the inverse of model's 3x3 is the transpose of normalMatrix's) and forward through the
// previous frame's matrices, as GetMotionInputs takes the rasterized point itself. Every term is linear in the offset, so
// adding to its values is exact. This is the one place a displaced point's motion is worked out.
MotionInputs GetOffsetMotionInputs(VSOutput input, float3 worldOffset)
{
    float3 objectOffset = mul(worldOffset, (float3x3)normalMatrix);
    float3 previousWorldOffset = mul((float3x3)previousModel, objectOffset);

    MotionInputs motionInputs = GetMotionInputs(input);
    motionInputs.currentClipPosition += mul(unjitteredViewProjection, float4(worldOffset, 0.0f));
    motionInputs.previousClipPosition += mul(previousViewProjection, float4(previousWorldOffset, 0.0f));
    motionInputs.viewDepths += float2(
        mul(view, float4(worldOffset, 0.0f)).z,
        mul(previousView, float4(previousWorldOffset, 0.0f)).z);
    return motionInputs;
}

// Every pixel shader. reliefDepth is PSMainParallax's: a parallax pixel then behaves as the point the view ray really
// meets (depth, motion vectors and the lift scale that brings ray origins back to the mesh surface) instead of the flat
// triangle. `depth` is the depth to store, the rasterized one wherever that does not apply.
// Masked materials (compile-time per entry point, so PSMain and PSMainParallax are unchanged): masked discards where the
// opacity falls below the material's cutoff; twoSided shades a back face (isFrontFace false) with its own facing frame.
// Masked materials, far alpha test (fence fix 2026-12-04): near pixels test the material's fixed cutoff. Where one pixel
// covers many opacity texels (a chain-link fence a few metres away), filtering averages thin strands below any fixed
// cutoff and the fence vanishes, whatever the mips keep. There the cutoff fades into per-pixel noise (interleaved gradient
// noise, moved every frame by the camera jitter), so a pixel passes with probability equal to its filtered opacity and
// DLSS Ray Reconstruction blends the passing pixels into the fence's true density (dithered opacity mask / hashed alpha,
// Wyman and McGuire 2017). Only on DLSS frames (non-zero textureMipBias, the frames that jitter and accumulate); the
// selection mask, the overlay depth and every ray keep the fixed cutoff.
// Foliage far-cutoff fix (2026-12-06): per material (MaterialDistantCutout, opacity flag bits 13-14). Small leaflets far
// away turned into a grain DLSS cannot average (sub-pixel holes move every frame), so foliage keeps the fixed cutoff
// (its opacity mips preserve coverage), or starts the noise later; the chain-link fence keeps the default.
static const float kMaskedFarStartTexels = 4.0f;   // Footprint (texels per pixel, major axis) where the noise starts.
static const float kMaskedFarFullTexels = 16.0f;   // ... and where it has fully replaced the fixed cutoff.
static const float kMaskedFarLateStartTexels = 16.0f;  // Dithered late: the same ramp, two mip levels further.
static const float kMaskedFarLateFullTexels = 64.0f;
static const uint kMaskedDistantDithered = 0u;
static const uint kMaskedDistantDitheredLate = 1u;
static const uint kMaskedDistantFixed = 2u;

float MaskedFarCutoff(Texture2D<float4> opacityTexture, SurfaceDetailResult detail, float2 uvDx, float2 uvDy,
    float2 pixel, float fixedCutoff, uint opacityFlags)
{
    const uint distantMode = maskedDistantCutoutOverride != 0u ? maskedDistantCutoutOverride - 1u :
        (opacityFlags >> GPU_MATERIAL_OPACITY_DISTANT_CUTOUT_SHIFT) & GPU_MATERIAL_OPACITY_DISTANT_CUTOUT_MASK;

    if(textureMipBias == 0.0f || distantMode == kMaskedDistantFixed)
    {
        return fixedCutoff;
    }

    const bool late = distantMode == kMaskedDistantDitheredLate;
    const float startTexels = late ? kMaskedFarLateStartTexels : kMaskedFarStartTexels;
    const float fullTexels = late ? kMaskedFarLateFullTexels : kMaskedFarFullTexels;

    uint width;
    uint height;
    opacityTexture.GetDimensions(width, height);
    const float2 size = float2(max(width, 1u), max(height, 1u));
    const float2 gradientX = (detail.explicitGradients ? detail.uvDx : uvDx) * size;
    const float2 gradientY = (detail.explicitGradients ? detail.uvDy : uvDy) * size;
    const float footprint = max(length(gradientX), length(gradientY)) * exp2(textureMipBias);
    const float far = saturate(log2(max(footprint, 1e-6f) / startTexels) / log2(fullTexels / startTexels));

    if(far <= 0.0f)
    {
        return fixedCutoff;
    }

    // A per-frame offset from the jitter (the only per-frame value here): the jittered and unjittered projections differ
    // by it.
    const uint4 jitterX = asuint(viewProjection[0] - unjitteredViewProjection[0]);
    const uint4 jitterY = asuint(viewProjection[1] - unjitteredViewProjection[1]);
    uint seed = (jitterX.x ^ jitterX.y ^ jitterX.z ^ jitterX.w) * 0x9E3779B1u;
    seed ^= (jitterY.x ^ jitterY.y ^ jitterY.z ^ jitterY.w) * 0x85EBCA77u;
    seed ^= seed >> 15;
    const float2 offset = float2(seed & 0xFFu, (seed >> 8) & 0xFFu) * 5.588238f;
    const float2 p = floor(pixel) + offset;
    const float noise = frac(52.9829189f * frac(dot(p, float2(0.06711056f, 0.00583715f))));
    return lerp(fixedCutoff, clamp(noise, 0.002f, 0.998f), far);
}

PSOutput ResolveGBuffer(VSOutput input, uint primitiveID, bool reliefDepth, bool masked, bool twoSided, bool isFrontFace,
    out float depth)
{
    PSOutput output;
#if !defined(MIP_STREAMING_OFF)
    output.mipFootprint = 1000.0f; // GBuffer::MipFootprintNone until the material's footprint is known.
#endif

#ifdef TRIANGLE_DISPLACEMENT
    // A displaced pixel faces the way its base triangle does, not the way its drawn triangle does. The drawn triangles are
    // the relief's upper-bound shell: where a vertex carries the top of the relief beside lower neighbours, its triangles
    // rise and fall steeply, and at grazing views the falling ones turn their back to the camera over a surface that faces
    // it. Their own winding culled them on single-sided materials (holes and saw teeth along silhouettes) and, on two-sided
    // ones, mirrored their frame, so the residual march ran towards the camera and found relief that lies behind the pixel
    // (opaque teeth beside the bars of a masked grate; 2026-12-10). The displaced pipelines cull nothing; here a
    // single-sided material drops what lies over a base triangle seen from behind, as culling the base mesh would.
    {
        const float3 baseWorld = mul(model, float4(input.baseObjectPosition, 1.0f)).xyz;
        const float3 basePlane = DisplacementPixelGeometricNormal(mul((float3x3)model, ddx(input.baseObjectPosition)),
            mul((float3x3)model, ddy(input.baseObjectPosition)), input.worldNormal);
        const bool baseFacesCamera = dot(basePlane, GetCameraWorldPosition() - baseWorld) >= 0.0f;

        if(!twoSided && !baseFacesCamera)
        {
            discard;
        }

        isFrontFace = baseFacesCamera;
    }
#endif

    // A back face of a two-sided material: the surface frame mirrored through the surface (normal reversed, tangent kept,
    // bitangent kept by reversing the handedness), so normal maps and the geometric normal face the viewer.
    if(twoSided && !isFrontFace)
    {
        input.worldNormal = -input.worldNormal;
        input.worldTangent.w = -input.worldTangent.w;
    }

    // Derivatives must precede divergent material-dependent control flow. The position's are taken in object space, where
    // its rounding is smallest.
    const float3 worldPosition = GetWorldPosition(input);
    float3 positionDx = mul((float3x3)model, ddx(input.objectPosition));
    float3 positionDy = mul((float3x3)model, ddy(input.objectPosition));
    float2 uvDx = ddx(input.uv);
    float2 uvDy = ddy(input.uv);
#ifdef TRIANGLE_DISPLACEMENT
    // The parallax march and the wall walk work in the base mesh's frame (the displaced triangles' own derivatives tilt
    // with the relief), and so does the stored geometric normal (below).
    const float3 basePositionDx = mul((float3x3)model, ddx(input.baseObjectPosition));
    const float3 basePositionDy = mul((float3x3)model, ddy(input.baseObjectPosition));
    const float referenceHeight = input.referenceHeight;
    // The unit normal's screen derivatives: the base surface's curvature for the silhouette test.
    const float3 unitNormal = normalize(input.worldNormal);
    const float3 normalDx = ddx(unitNormal);
    const float3 normalDy = ddy(unitNormal);
#else
    const float3 basePositionDx = positionDx;
    const float3 basePositionDy = positionDy;
    const float referenceHeight = 0.0f;
#endif

    // Reuse the normal descriptor DWORD for access to the complete GPU material.
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    GPUMaterial material = materials[materialIndex];
    uint normalTextureIndex = material.normalTextureIndex;

    // Parallax occlusion mapping (SurfaceDetail.hlsli): the UV where the view ray meets the material's height field. The
    // mesh itself carries no relief, so its reference height is 0.
    SurfaceDetailResult detail;
    detail.uv = input.uv;
    detail.height = 0.0f;
    detail.viewCosine = 0.0f;
    detail.fade = 0.0f;
    detail.displaced = false;
    detail.explicitGradients = false;
    detail.uvDx = uvDx;
    detail.uvDy = uvDy;
    detail.heightSlope = float2(0.0f, 0.0f);
    detail.wallNormal = float3(0.0f, 0.0f, 1.0f);

    // The offset from the rasterized point to the visible point of the relief (zero for every other pixel).
    float3 reliefOffset = float3(0.0f, 0.0f, 0.0f);

    if(SurfaceDetailUsesParallax(material))
    {
        float3 worldViewDirection;

        if(TryGetWorldViewDirection(worldPosition, worldViewDirection))
        {
#if defined(TRIANGLE_DISPLACEMENT) && defined(DISPLACEMENT_NO_RESIDUAL)
            // DisplacementMeshNoResidual.hlsl (ENGINE_DISPLACEMENT_RESIDUAL=0, a comparison switch): the drawn geometry
            // alone, without the residual march.
            detail.height = referenceHeight;
#elif defined(TRIANGLE_DISPLACEMENT)
            // The residual march walks the relief down from the shell, the way the base triangle's front faces. A
            // two-sided material seen from behind its base triangle has no relief on that side to walk (the march in the
            // mirrored frame ran across the drawn shell's own displacement and tore the surface apart): it shows the
            // drawn shell as it is.
            if(isFrontFace)
            {
                detail = TriangleResidualResolve(material, input.uv, uvDx, uvDy, basePositionDx, basePositionDy,
                    input.worldNormal, input.worldTangent, worldViewDirection, referenceHeight);

                // Silhouettes: a view ray that leaves the surface (over its curvature or past an open or sharp base
                // edge) before it meets the relief shows what lies behind, as the relief itself would. Other pixels
                // keep the march's result.
                if(DisplacementResidualExits(material, primitiveID, triangleDisplacementEdges, detail, input.uv, uvDx,
                    uvDy, basePositionDx, basePositionDy, input.worldNormal, normalDx, normalDy, input.worldTangent,
                    worldViewDirection, referenceHeight))
                {
                    discard;
                }
            }
            else
            {
                detail.height = referenceHeight;
            }
#else
            detail = SurfaceDetailResolve(material, sampler0, input.uv, uvDx, uvDy, basePositionDx, basePositionDy,
                input.worldNormal, input.worldTangent, worldViewDirection, referenceHeight);
#endif

            if(reliefDepth)
            {
                // The residual relief below the drawn surface (a displaced draw's surface is already at its height).
                SurfaceDetailResult residual = detail;
                residual.height -= referenceHeight;
                reliefOffset = SurfaceDetailWorldOffset(residual, worldViewDirection);

#ifndef TRIANGLE_DISPLACEMENT

                // Silhouette parallax occlusion mapping: a view ray that leaves the mesh before it meets the relief
                // shows what lies behind. Only parallax draws, whose identity names their triangle.
                bool silhouette = (material.lobeFlags & GPU_MATERIAL_PARALLAX_SILHOUETTE) != 0u && detail.displaced &&
                    rasterInstance != 0xFFFFFFFFu && instanceDataIndex != 0xFFFFFFFFu;

                if(silhouette)
                {
                    StructuredBuffer<RayTracingInstanceData> instances = ResourceDescriptorHeap[instanceDataIndex];

                    if(SurfaceDetailLeavesSilhouette(instances[rasterInstance], rasterPrimitiveBase + primitiveID,
                        detail.uv, material.uvTransform))
                    {
                        discard;
                    }
                }
#endif
            }

            // Steep relief walls sample their own texture instead of the edge smeared down them (after the silhouette
            // test, which needs the hit's UV).
            SurfaceDetailWallWalk(material, sampler0, detail, input.worldNormal, input.worldTangent, basePositionDx,
                basePositionDy, uvDx, uvDy, input.position.xy);
        }
    }

    // Memory expansion phase E: the finest footprint this material is read at (MipFeedback.hlsli), before the alpha test can
    // discard the pixel (its texels were still read). Into G-buffer target 5, which MipFeedbackReduce.hlsl reduces per
    // material: a UAV write here would turn off early depth testing.
#if !defined(MIP_STREAMING_OFF)
    output.mipFootprint = MipFeedbackRasterLogFootprint(detail.explicitGradients ? detail.uvDx : uvDx,
        detail.explicitGradients ? detail.uvDy : uvDy, textureMipBias);
#endif

    // The alpha test, at the parallax-shifted UV (opacity texture or base color alpha, times geometry_opacity).
    if(masked)
    {
        float opacity = material.geometryOpacity;
        float cutoff = material.opacityCutoff;

        if(material.opacityTextureIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> opacityTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.opacityTextureIndex)];
            opacity *= SurfaceDetailSample(opacityTexture, sampler0, detail, textureMipBias).r;
            cutoff = MaskedFarCutoff(opacityTexture, detail, uvDx, uvDy, input.position.xy, material.opacityCutoff,
                material.opacityFlags);
        }

        if(opacity < cutoff)
        {
            discard;
        }
    }

    const bool relief = any(reliefOffset != 0.0f);
#ifdef TRIANGLE_DISPLACEMENT
    // A displaced pixel lies off its ray tracing triangle (the base mesh) even without residual relief.
    const bool displaced = true;
#else
    const bool displaced = false;
#endif
    depth = input.position.z;

    if(relief)
    {
        depth = GetReliefDepth(worldPosition + reliefOffset, input.position.z);
    }

    Texture2D<float4> baseColorTexture =
        ResourceDescriptorHeap[
            textureIndex
        ];

    float3 sampledBaseColor =
        WorkingFromAsset(SurfaceDetailSample(baseColorTexture, sampler0, detail, textureMipBias).rgb);

    // Vertex colors: the tint acts as part of the base color texture.
    float vertexColorOcclusion = 1.0f;
    float vertexColorRoughness = 1.0f;

    if((material.lobeFlags & GPU_MATERIAL_VERTEX_COLOR) != 0u)
    {
        const uint layerFlags = materials[materialIndex].layerFlags;
        sampledBaseColor *= MaterialVertexColorTint(layerFlags, input.vertexColor);
        vertexColorOcclusion = MaterialVertexColorScale(layerFlags, input.vertexColor, VERTEX_COLOR_ROUTE_OCCLUSION);
        vertexColorRoughness = MaterialVertexColorScale(layerFlags, input.vertexColor, VERTEX_COLOR_ROUTE_ROUGHNESS);
    }

    float3 finalBaseColor =
        baseColor *
        sampledBaseColor;

    // P-13: a subsurface material stores its front color (MaterialSubsurfaceFrontColor); the path tracer recovers the
    // transmitted albedo from it.
    if(MaterialHasSubsurface(material))
    {
        float3 subsurfaceTextureValue = 1.0f.xxx;

        if(material.subsurfaceTextureIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> subsurfaceTexture =
                ResourceDescriptorHeap[NonUniformResourceIndex(material.subsurfaceTextureIndex)];
            subsurfaceTextureValue = WorkingFromAsset(SurfaceDetailSample(subsurfaceTexture, sampler0, detail, textureMipBias).rgb);
        }

        finalBaseColor = MaterialSubsurfaceFrontColor(material, finalBaseColor,
            MaterialSubsurfaceTexel(material, sampledBaseColor, subsurfaceTextureValue));
    }

    bool useARM = material.armTextureIndex != 0xFFFFFFFFu && material.preferARM != 0u;
    float2 armRoughnessMetallic = float2(1.0f, 1.0f);
    float materialAO = 1.0f;
    if(useARM)
    {
        Texture2D<float4> armTexture = ResourceDescriptorHeap[
            NonUniformResourceIndex(material.armTextureIndex)];
        float3 sampledARM = SurfaceDetailSample(armTexture, sampler0, detail, textureMipBias).rgb;
        armRoughnessMetallic = sampledARM.gb;
        materialAO = saturate(sampledARM.r);
    }
    else if(material.aoTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> aoTexture = ResourceDescriptorHeap[
            NonUniformResourceIndex(material.aoTextureIndex)];
        materialAO = saturate(SurfaceDetailSample(aoTexture, sampler0, detail, textureMipBias).r);
    }

    float finalRoughness = roughness;
    if(useARM)
    {
        finalRoughness = saturate(roughness * armRoughnessMetallic.x);
    }
    else if(roughnessTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> roughnessTexture = ResourceDescriptorHeap[roughnessTextureIndex];
        float sampledRoughness = SurfaceDetailSample(roughnessTexture, sampler0, detail, textureMipBias).r;
        finalRoughness = saturate(roughness * sampledRoughness);
    }

    finalRoughness *= vertexColorRoughness;
    materialAO *= vertexColorOcclusion;

    output.material =
        float4(
            finalBaseColor,
            finalRoughness
        );

    float3 N = normalize(input.worldNormal);
    float3 mappedNormal = N;

    if(normalTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> normalTexture = ResourceDescriptorHeap[normalTextureIndex];
        float2 normalXY = SurfaceDetailSample(normalTexture, sampler0, detail, textureMipBias).rg * 2.0f - 1.0f;
        float normalZ = sqrt(saturate(1.0f - dot(normalXY, normalXY)));
        float3 sampledNormal = SurfaceDetailOnWall(detail, float3(normalXY, normalZ));
        float3 tangent = input.worldTangent.xyz - N * dot(N, input.worldTangent.xyz);
        float tangentLengthSquared = dot(tangent, tangent);
        float sampledLengthSquared = dot(sampledNormal, sampledNormal);
        float handedness = input.worldTangent.w;
        if(all(isfinite(N)) && all(isfinite(tangent)) &&
           isfinite(tangentLengthSquared) && tangentLengthSquared > 1.0e-8f &&
           all(isfinite(sampledNormal)) && isfinite(sampledLengthSquared) &&
           sampledLengthSquared > 1.0e-8f && isfinite(handedness) && abs(handedness) > 1.0e-8f)
        {
            float3 T = normalize(tangent);
            float3 B = cross(N, T) * handedness;
            float3 worldMappedNormal = T * sampledNormal.x + B * sampledNormal.y + N * sampledNormal.z;
            float mappedLengthSquared = dot(worldMappedNormal, worldMappedNormal);

            if(all(isfinite(B)) && all(isfinite(worldMappedNormal)) &&
               isfinite(mappedLengthSquared) && mappedLengthSquared > 1.0e-8f)
            {
                mappedNormal = normalize(worldMappedNormal);
            }
        }
    }

    output.surface = float4(mappedNormal, MaterialRowEncode(materialIndex));

    // Every OpenPBR material has a metalness (base_metalness), textured by ARM blue or the metallic texture.
    float effectiveMetallic = saturate(material.metallic);
    if(useARM)
    {
        effectiveMetallic = saturate(effectiveMetallic * armRoughnessMetallic.y);
    }
    else if(material.metallicTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> metallicTexture = ResourceDescriptorHeap[
            NonUniformResourceIndex(material.metallicTextureIndex)];
        float sampledMetallic = SurfaceDetailSample(metallicTexture, sampler0, detail, textureMipBias).r;
        effectiveMetallic = saturate(effectiveMetallic * sampledMetallic);
    }

    // The geometric normal is the triangle's own plane (the screen derivatives of the world position span it), oriented
    // like the interpolated normal, exactly as the ray tracers' hits build it (PathTraceClosestHitBody.hlsli). Readers use
    // it for back-face tests and ray offsets: a smoothed normal there tilts away from the camera on curved low-poly
    // surfaces (corrugated awnings) and turns visible faces black.
    // A displaced pixel stores its base triangle's plane instead (DisplacementPixelGeometricNormal): the drawn triangles
    // are the relief's upper-bound shell and tilt steeply where the surface is flat.
    float3 interpolatedNormal = normalize(input.worldNormal);
#ifdef TRIANGLE_DISPLACEMENT
    const float3 faceNormal = DisplacementPixelGeometricNormal(basePositionDx, basePositionDy, interpolatedNormal);
#else
    float3 faceNormal = cross(positionDx, positionDy);
    float faceLengthSquared = dot(faceNormal, faceNormal);

    if(faceLengthSquared > 1.0e-30f && isfinite(faceLengthSquared))
    {
        faceNormal *= rsqrt(faceLengthSquared);
        faceNormal = dot(faceNormal, interpolatedNormal) < 0.0f ? -faceNormal : faceNormal;
    }
    else
    {
        faceNormal = interpolatedNormal;
    }
#endif

    output.geometricNormal = float4(faceNormal, effectiveMetallic);

    output.motion = float4(0.0f, 0.0f, 0.0f, 0.0f);
    output.identity = rasterInstance == 0xFFFFFFFFu ? uint2(0xFFFFFFFFu, 0xFFFFFFFFu) :
        uint2(rasterInstance + 1u, rasterPrimitiveBase + primitiveID);

    // A relief or displaced pixel is never an eligible mirror: PSR recovers a mirror as its flat triangle.
    if(psrEligibility != 0u && rasterInstance != 0xFFFFFFFFu && !relief && !displaced)
    {
        StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];

        if(PsrRasterEligible(uint2(input.position.xy), input.position.z, output.material, output.surface,
            output.geometricNormal, GetLiftCamera(), materials))
        {
            output.identity.x |= PSR_IDENTITY_ELIGIBLE;
        }
    }

    // The pixel's lift scale, as the stored geometric normal's length (PrimarySurfaceLift.hlsli).
    // Close-range displacement's shell exit (§5.10): a displaced material is traced as its displaced ray tracing mesh,
    // which may lie anywhere up to the relief's top, so rays from any of its pixels (displaced or parallax) start at that
    // top over the base point; the shell march covers the way up from the shaded point.
    const bool shellExit = material.surfaceDetailMode == SurfaceDetailModeGeometryWithParallaxFallback &&
        SurfaceDetailUsesParallax(material);
    // Heights are world metres along the world normal (SurfaceDetail.hlsli), and a scaled instance's displaced mesh keeps
    // its relief in world metres too (DisplacementPass's scaled records), so the exit is never multiplied by the model's
    // scale. It once was, by the largest axis: a 460 m sidewalk box put every ray's origin ~15 m above the pavement, where
    // signs that cannot reach the ground lit it.
    const float3 exitDirection = normalize(input.worldNormal) *
        max(max(material.heightBias, material.heightBias + material.heightScale), 0.0f);
#ifdef TRIANGLE_DISPLACEMENT
    if(displaced)
    {
        // Measured against the shell exit over the base point under the pixel and the base triangle's plane.
        const float3 basePosition = mul(model, float4(input.baseObjectPosition, 1.0f)).xyz;
        output.geometricNormal.xyz *= PathTracePrimaryReliefLiftScale(uint2(input.position.xy), depth,
            basePosition + (shellExit ? exitDirection : float3(0.0f, 0.0f, 0.0f)), output.geometricNormal.xyz,
            cross(basePositionDx, basePositionDy), GetLiftCamera());
    }
    else
#endif
    if(shellExit && all(isfinite(exitDirection)))
    {
        // A displaced material's parallax pixel: the same exit over the mesh point.
        output.geometricNormal.xyz *= PathTracePrimaryReliefLiftScale(uint2(input.position.xy), depth,
            worldPosition + exitDirection, output.geometricNormal.xyz, cross(positionDx, positionDy), GetLiftCamera());
    }
    else if(relief)
    {
        // On every frame: the stored depth lies under the mesh, and every pass that traces from it reads this scale to
        // return to the mesh surface. The screen derivatives of the position span the triangle's own plane.
        output.geometricNormal.xyz *= PathTracePrimaryReliefLiftScale(uint2(input.position.xy), depth, worldPosition,
            output.geometricNormal.xyz, cross(positionDx, positionDy), GetLiftCamera());
    }
    else if(primarySurfaceLiftScale != 0u && !PsrIdentityEligible(output.identity.x))
    {
        // The path tracer's lift scale. An eligible mirror keeps its unit normal: PSR recovers the mirror from its
        // triangle, not from this sample.
        output.geometricNormal.xyz *= PathTracePrimaryRasterLiftScale(uint2(input.position.xy), input.position.z,
            worldPosition, output.geometricNormal.xyz, GetLiftCamera());
    }

    MotionInputs motionInputs;

    if(relief)
    {
        motionInputs = GetOffsetMotionInputs(input, reliefOffset);
    }
    else
    {
        motionInputs = GetMotionInputs(input);
    }

    if(all(isfinite(motionInputs.currentClipPosition)) &&
       all(isfinite(motionInputs.previousClipPosition)) &&
       all(isfinite(motionInputs.viewDepths)) &&
       abs(motionInputs.currentClipPosition.w) > 1.0e-6f &&
       abs(motionInputs.previousClipPosition.w) > 1.0e-6f)
    {
        float2 currentNDC =
            motionInputs.currentClipPosition.xy / motionInputs.currentClipPosition.w;
        float2 previousNDC =
            motionInputs.previousClipPosition.xy / motionInputs.previousClipPosition.w;

        float2 currentUV =
            currentNDC * float2(0.5f, -0.5f) + float2(0.5f, 0.5f);
        float2 previousUV =
            previousNDC * float2(0.5f, -0.5f) + float2(0.5f, 0.5f);

        float2 motion = currentUV - previousUV;

        float4 motionVector = float4(
            motion,
            motionInputs.viewDepths.y - motionInputs.viewDepths.x,
            0.0f
        );

        if(all(isfinite(motionVector)))
        {
            output.motion = motionVector;
        }
    }

    output.motion.a = materialAO;

    return output;
}

// Every draw whose material has no parallax: the depth is the rasterizer's.
PSOutput PSMain(VSOutput input, TRIANGLE_PRIMITIVE_INPUTS)
{
    TRIANGLE_SET_PRIMITIVE_INPUTS
    float depth;
    return ResolveGBuffer(input, primitiveID, false, false, false, true, depth);
}

// Draws whose material uses parallax occlusion mapping (SurfaceDetailUsesParallax; the renderer selects the pipeline per
// draw), so that only they pay for a pixel shader that writes depth.
PSParallaxOutput PSMainParallax(VSOutput input, TRIANGLE_PRIMITIVE_INPUTS)
{
    TRIANGLE_SET_PRIMITIVE_INPUTS
    PSParallaxOutput output;
    output.targets = ResolveGBuffer(input, primitiveID, true, false, false, true, output.depth);
    return output;
}

// Masked and two-sided materials (Renderer::SelectGeometryPipeline): the same G-buffer with the alpha test and/or both
// faces. Two-sided pipelines cull nothing; the masked ones discard, so only masked draws lose early depth writes.
PSOutput PSMainMasked(VSOutput input, TRIANGLE_PRIMITIVE_INPUTS)
{
    TRIANGLE_SET_PRIMITIVE_INPUTS
    float depth;
    return ResolveGBuffer(input, primitiveID, false, true, false, true, depth);
}

PSOutput PSMainTwoSided(VSOutput input, TRIANGLE_PRIMITIVE_INPUTS, bool isFrontFace : SV_IsFrontFace)
{
    TRIANGLE_SET_PRIMITIVE_INPUTS
    float depth;
    return ResolveGBuffer(input, primitiveID, false, false, true, isFrontFace, depth);
}

PSOutput PSMainMaskedTwoSided(VSOutput input, TRIANGLE_PRIMITIVE_INPUTS, bool isFrontFace : SV_IsFrontFace)
{
    TRIANGLE_SET_PRIMITIVE_INPUTS
    float depth;
    return ResolveGBuffer(input, primitiveID, false, true, true, isFrontFace, depth);
}

PSParallaxOutput PSMainParallaxMasked(VSOutput input, TRIANGLE_PRIMITIVE_INPUTS)
{
    TRIANGLE_SET_PRIMITIVE_INPUTS
    PSParallaxOutput output;
    output.targets = ResolveGBuffer(input, primitiveID, true, true, false, true, output.depth);
    return output;
}

PSParallaxOutput PSMainParallaxTwoSided(VSOutput input, TRIANGLE_PRIMITIVE_INPUTS,
    bool isFrontFace : SV_IsFrontFace)
{
    TRIANGLE_SET_PRIMITIVE_INPUTS
    PSParallaxOutput output;
    output.targets = ResolveGBuffer(input, primitiveID, true, false, true, isFrontFace, output.depth);
    return output;
}

PSParallaxOutput PSMainParallaxMaskedTwoSided(VSOutput input, TRIANGLE_PRIMITIVE_INPUTS,
    bool isFrontFace : SV_IsFrontFace)
{
    TRIANGLE_SET_PRIMITIVE_INPUTS
    PSParallaxOutput output;
    output.targets = ResolveGBuffer(input, primitiveID, true, true, true, isFrontFace, output.depth);
    return output;
}

// Forward transparency F0 (decision N2): the emissive pass (Renderer::RecordEmissionPass). After the G-buffer pass, every
// emissive submesh the G-buffer drew is drawn again with this pixel shader into the R11G11B10 emission target, against
// the G-buffer depth (LESS_EQUAL, no depth writes, no other state). A pixel keeps the emission only where the G-buffer
// shows this triangle: with an exact TLAS mapping its identity must match (exact under parallax depth, silhouettes and
// the alpha test); a draw without one relies on the depth test and repeats the alpha test. The emission is read at the
// flat (unparallaxed) UV.
cbuffer EmissionConstants : register(b3)
{
    // The G-buffer identity target's SRV.
    uint gBufferIdentityIndex;
    // GPU value per nit (the reference exposure's render scale): materials author emission in nits.
    float emissionScale;
}

// Discards a pixel where the G-buffer does not show this triangle.
void DiscardHiddenSurface(VSOutput input, uint primitiveID, GPUMaterial material, float2 uvDx, float2 uvDy)
{
    if(rasterInstance != 0xFFFFFFFFu)
    {
        Texture2D<uint2> identityTexture = ResourceDescriptorHeap[gBufferIdentityIndex];
        uint2 identity = identityTexture.Load(int3(int2(input.position.xy), 0));
        identity.x = PsrIdentityInstance(identity.x);

        if(any(identity != uint2(rasterInstance + 1u, rasterPrimitiveBase + primitiveID)))
        {
            discard;
        }
    }
    else if((material.opacityFlags & GPU_MATERIAL_OPACITY_MODE_MASK) == GPU_MATERIAL_OPACITY_MODE_MASKED)
    {
        // ResolveGBuffer's alpha test at the flat UV.
        SurfaceDetailResult detail;
        detail.uv = input.uv;
        detail.height = 0.0f;
        detail.viewCosine = 0.0f;
        detail.fade = 0.0f;
        detail.displaced = false;
        detail.explicitGradients = false;
        detail.uvDx = uvDx;
        detail.uvDy = uvDy;
        detail.heightSlope = float2(0.0f, 0.0f);
        detail.wallNormal = float3(0.0f, 0.0f, 1.0f);
        float opacity = material.geometryOpacity;
        float cutoff = material.opacityCutoff;

        if(material.opacityTextureIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> opacityTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.opacityTextureIndex)];
            opacity *= SurfaceDetailSample(opacityTexture, sampler0, detail, textureMipBias).r;
            cutoff = MaskedFarCutoff(opacityTexture, detail, uvDx, uvDy, input.position.xy, material.opacityCutoff,
                material.opacityFlags);
        }

        if(opacity < cutoff)
        {
            discard;
        }
    }
}

float4 PSEmission(VSOutput input, uint primitiveID : SV_PrimitiveID) : SV_Target0
{
    float2 uvDx = ddx(input.uv);
    float2 uvDy = ddy(input.uv);
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    GPUMaterial material = materials[materialIndex];
    DiscardHiddenSurface(input, primitiveID, material, uvDx, uvDy);

    float3 emission = material.emission;

    if(material.emissionTextureIndex != 0xFFFFFFFFu)
    {
        // The derivatives come from before the discards; the DLSS mip bias as the G-buffer's samples use it.
        Texture2D<float4> emissionTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.emissionTextureIndex)];
        float gradientScale = exp2(textureMipBias);
        emission *= WorkingFromAsset(emissionTexture.SampleGrad(sampler0, input.uv, uvDx * gradientScale, uvDy * gradientScale).rgb);
    }

    return float4(max(emission, 0.0f) * emissionScale, 1.0f);
}

// Layer maps (Renderer::RecordLayerMapPass): every submesh of a material with layer maps is drawn again, as the emissive pass
// draws its own, to store the texture coordinates ResolveGBuffer sampled the material at (MaterialEncodeLayerMapUV).
float4 PSLayerMapUV(VSOutput input, uint primitiveID : SV_PrimitiveID, bool isFrontFace : SV_IsFrontFace) : SV_Target0
{
    // Derivatives must precede divergent control flow.
    const float3 worldPosition = GetWorldPosition(input);
    float3 positionDx = mul((float3x3)model, ddx(input.objectPosition));
    float3 positionDy = mul((float3x3)model, ddy(input.objectPosition));
    float2 uvDx = ddx(input.uv);
    float2 uvDy = ddy(input.uv);
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    GPUMaterial material = materials[materialIndex];
    DiscardHiddenSurface(input, primitiveID, material, uvDx, uvDy);

    float2 uv = input.uv;
    float3 worldViewDirection;

    if(SurfaceDetailUsesParallax(material) && TryGetWorldViewDirection(worldPosition, worldViewDirection))
    {
        // A back face's mirrored frame, as ResolveGBuffer's.
        float facing = isFrontFace ? 1.0f : -1.0f;
        float4 worldTangent = float4(input.worldTangent.xyz, input.worldTangent.w * facing);
        SurfaceDetailResult detail = SurfaceDetailResolve(material, sampler0, input.uv, uvDx, uvDy, positionDx, positionDy,
            input.worldNormal * facing, worldTangent, worldViewDirection, 0.0f);
        // The same wall walk as ResolveGBuffer, so the layer maps read where the G-buffer did.
        SurfaceDetailWallWalk(material, sampler0, detail, input.worldNormal * facing, worldTangent, positionDx, positionDy,
            uvDx, uvDy, input.position.xy);
        uv = detail.uv;

        if(detail.explicitGradients)
        {
            uvDx = detail.uvDx;
            uvDy = detail.uvDy;
        }
    }

    return MaterialEncodeLayerMapUV(uv, MaterialLayerMapFootprint(uvDx, uvDy, textureMipBias));
}

// Vertex colors (Renderer::RecordVertexColorPass): every submesh of a material that routes one to its coat, fuzz or specular
// is drawn again to store the color.
float4 PSVertexColor(VSOutput input, uint primitiveID : SV_PrimitiveID) : SV_Target0
{
    // Derivatives must precede divergent control flow.
    float2 uvDx = ddx(input.uv);
    float2 uvDy = ddy(input.uv);
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    DiscardHiddenSurface(input, primitiveID, materials[materialIndex], uvDx, uvDy);
    return saturate(input.vertexColor);
}

// Editor view modes (Renderer::RecordViewMode): the scene view's Unlit, Wireframe and Shaded Wireframe modes draw the frame's
// geometry again at the output extent, after tone mapping, with the unjittered camera, into the display-encoded final image.
// DisplacementMesh.hlsl includes this file, so displaced patches get the same entry points.

float3 ViewModeLinearToSRGB(float3 value)
{
    value = saturate(value);
    return select(value <= 0.0031308f, value * 12.92f, 1.055f * pow(value, 1.0f / 2.4f) - 0.055f);
}

// Unlit: the G-buffer's base color (textures, vertex colors, parallax and the alpha test as the G-buffer resolves them), with
// the material's emission color added at full brightness so emissive surfaces still read.
float4 ViewModeUnlitColor(VSOutput input, PSOutput targets)
{
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    GPUMaterial material = materials[materialIndex];
    float3 emission = max(material.emission, 0.0f);

    if(material.emissionTextureIndex != 0xFFFFFFFFu && any(emission > 0.0f))
    {
        Texture2D<float4> emissionTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.emissionTextureIndex)];
        emission *= WorkingFromAsset(emissionTexture.Sample(sampler0, input.uv).rgb);
    }

    const float peak = max(max(emission.r, emission.g), emission.b);
    emission = peak > 1.0f ? emission / peak : emission;
    // Display-encoded: the working color space's values back in Rec.709 (identity in Rec.709).
    return float4(ViewModeLinearToSRGB(Rec709FromWorking(targets.material.rgb + emission)), 1.0f);
}

struct ViewModeParallaxOutput
{
    float4 color : SV_Target0;
    float depth : SV_DepthLessEqual;
};

float4 PSUnlit(VSOutput input, uint primitiveID : SV_PrimitiveID) : SV_Target0
{
    float depth;
    return ViewModeUnlitColor(input, ResolveGBuffer(input, primitiveID, false, false, false, true, depth));
}

ViewModeParallaxOutput PSUnlitParallax(VSOutput input, uint primitiveID : SV_PrimitiveID)
{
    ViewModeParallaxOutput output;
    output.color = ViewModeUnlitColor(input, ResolveGBuffer(input, primitiveID, true, false, false, true, output.depth));
    return output;
}

float4 PSUnlitMasked(VSOutput input, uint primitiveID : SV_PrimitiveID) : SV_Target0
{
    float depth;
    return ViewModeUnlitColor(input, ResolveGBuffer(input, primitiveID, false, true, false, true, depth));
}

ViewModeParallaxOutput PSUnlitParallaxMasked(VSOutput input, uint primitiveID : SV_PrimitiveID)
{
    ViewModeParallaxOutput output;
    output.color = ViewModeUnlitColor(input, ResolveGBuffer(input, primitiveID, true, true, false, true, output.depth));
    return output;
}

float4 PSUnlitTwoSided(VSOutput input, uint primitiveID : SV_PrimitiveID, bool isFrontFace : SV_IsFrontFace) : SV_Target0
{
    float depth;
    return ViewModeUnlitColor(input, ResolveGBuffer(input, primitiveID, false, false, true, isFrontFace, depth));
}

ViewModeParallaxOutput PSUnlitParallaxTwoSided(VSOutput input, uint primitiveID : SV_PrimitiveID,
    bool isFrontFace : SV_IsFrontFace)
{
    ViewModeParallaxOutput output;
    output.color = ViewModeUnlitColor(input, ResolveGBuffer(input, primitiveID, true, false, true, isFrontFace, output.depth));
    return output;
}

float4 PSUnlitMaskedTwoSided(VSOutput input, uint primitiveID : SV_PrimitiveID, bool isFrontFace : SV_IsFrontFace) : SV_Target0
{
    float depth;
    return ViewModeUnlitColor(input, ResolveGBuffer(input, primitiveID, false, true, true, isFrontFace, depth));
}

ViewModeParallaxOutput PSUnlitParallaxMaskedTwoSided(VSOutput input, uint primitiveID : SV_PrimitiveID,
    bool isFrontFace : SV_IsFrontFace)
{
    ViewModeParallaxOutput output;
    output.color = ViewModeUnlitColor(input, ResolveGBuffer(input, primitiveID, true, true, true, isFrontFace, output.depth));
    return output;
}

// Wireframe: light lines on the plain background, or dark lines blended over the lit image (Shaded Wireframe).
float4 PSWireframe(VSOutput input) : SV_Target0
{
    return float4(0.82f, 0.84f, 0.86f, 1.0f);
}

float4 PSWireframeShaded(VSOutput input) : SV_Target0
{
    return float4(0.0f, 0.0f, 0.0f, 0.55f);
}

// The depth prepass of the wireframe modes (hidden lines): writes nothing but depth.
void PSViewModeDepth(VSOutput input)
{
}
