#ifndef ENGINE_SURFACE_ACCUMULATION
#define ENGINE_SURFACE_ACCUMULATION

#include "ColorSpace.hlsli"

// Decal phase P0 (build/decals/Decal_System_Design.md §7.2, decision DC7): what lands on a surface after its material is
// resolved. Every renderer path calls SurfaceAccumulationResolve with the surface it already has (base color, roughness,
// metalness, normals, the material's decal groups) and gets it back with the decals of its cell applied, so a decal changes only
// existing material values and never adds a payload field.
//
// Tiers name the caller:
// - Primary: the raster G-buffer (DecalResolve.hlsl). Every decal of the cell, normals included.
// - Reference: the Reference path tracer, at every vertex. As Primary.
// - Hit: real-time ray-traced hits (path-traced bounces, ReSTIR reconnections, Ray Tracing mode reflections and GI). Color,
//   roughness and metalness only, at most SURFACE_ACCUMULATION_HIT_DECALS decals (the highest priorities covering the
//   point), and a decal is skipped where the ray cone is wider than the decal (its texture would average to its mean).
// - Glass: forward-rendered glass and path-traced glass hits. As Hit, and the decal also changes the glass's specular weight
//   and transmission (dirt on glass blocks light).
// Paint, Multiply and NormalOnly are applied; Emissive decals (phase P2) add emission at the Primary and Reference tiers.
//
// Phase P4: after the decals, surface accumulation (§8): the amounts of the accumulation volume (AccumulationShared.hlsli) plus
// those Accumulation decals add, applied in the contract's order: grime, soot and dust (dry deposits), then wetness (darkening
// by porosity, smoother, puddles where water stands in low areas), then snow and ice last. Surfaces whose material does not
// accept accumulation (foliage by default) keep their values. Every tier applies it; only Primary and Reference flatten normals.
//
// Texture levels come from the cone footprint (RayCone.hlsli), never from screen derivatives, so every tier picks its level the
// same way.

#include "AccumulationShared.hlsli"
#include "DecalShared.hlsli"
#include "MipFeedback.hlsli"
#include "RayCone.hlsli"

static const uint SURFACE_ACCUMULATION_TIER_PRIMARY = 0u;
static const uint SURFACE_ACCUMULATION_TIER_HIT = 1u;
static const uint SURFACE_ACCUMULATION_TIER_GLASS = 2u;
static const uint SURFACE_ACCUMULATION_TIER_REFERENCE = 3u;

// Hit and Glass tiers apply at most this many decals per point.
static const uint SURFACE_ACCUMULATION_HIT_DECALS = 4u;

// The receiver's cosine against the view never counts below this when widening a footprint (grazing views stay finite).
static const float SURFACE_ACCUMULATION_MINIMUM_COSINE = 0.05f;

// The decal tables a resolve reads: bindless descriptors of the record, material and cell buffers, and the hash's shape.
struct SurfaceAccumulationTables
{
    uint recordBufferIndex;
    uint materialBufferIndex;
    uint cellBufferIndex;
    uint hashMask;
    uint maximumProbe;
    // The decal groups some visible decal receives on (MaterialDecalGroup bits): a surface in none of them skips the lookup.
    uint receiverGroups;
    // Phase P2: the dynamic hash (decals that move), looked up after the world hash; dynamicMaximumProbe 0: none.
    uint dynamicCellBufferIndex;
    uint dynamicHashMask;
    uint dynamicMaximumProbe;
    // Phase P4: decals exist this frame (0: only the accumulation volume), and the volume (maximumProbe 0: no brick).
    uint decalCount;
    AccumulationVolume accumulation;
    // Some material routes vertex colors to accumulation amounts (SurfaceAccumulationVertexAmounts).
    uint vertexAmounts;
    // p5-emissive-lights: some visible decal emits.
    uint emittingDecals;
};

// The tables as the ray-traced tiers find them: one element in a buffer the decal pass keeps current (GPUDecalFrame in
// src/Renderer/Decals/DecalGpuTypes.h), so a shader needs one descriptor index (DECAL_INDEX_NONE without decals).
struct GPUDecalFrame
{
    uint recordBufferIndex;
    uint materialBufferIndex;
    uint cellBufferIndex;
    uint hashMask;

    uint maximumProbe;
    uint decalCount;
    uint receiverGroups;
    uint dynamicCellBufferIndex;

    uint dynamicHashMask;
    uint dynamicMaximumProbe;
    // Phase P4: the accumulation volume; accumulationMaximumProbe 0: no brick resident.
    uint accumulationPoolIndex;
    uint accumulationHashIndex;

    uint accumulationMaximumProbe;
    uint accumulationHashMask;
    uint vertexAmounts;
    uint emittingDecals;
};

// False without decals this frame (the caller skips every decal step).
bool SurfaceAccumulationLoadTables(uint frameIndex, out SurfaceAccumulationTables tables)
{
    tables = (SurfaceAccumulationTables)0;

    if(frameIndex == DECAL_INDEX_NONE)
    {
        return false;
    }

    StructuredBuffer<GPUDecalFrame> frames = ResourceDescriptorHeap[frameIndex];
    const GPUDecalFrame frame = frames[0];
    tables.recordBufferIndex = frame.recordBufferIndex;
    tables.materialBufferIndex = frame.materialBufferIndex;
    tables.cellBufferIndex = frame.cellBufferIndex;
    tables.hashMask = frame.hashMask;
    tables.maximumProbe = frame.maximumProbe;
    tables.receiverGroups = frame.receiverGroups;
    tables.dynamicCellBufferIndex = frame.dynamicCellBufferIndex;
    tables.dynamicHashMask = frame.dynamicHashMask;
    tables.dynamicMaximumProbe = frame.dynamicMaximumProbe;
    tables.decalCount = frame.decalCount;
    tables.accumulation.poolIndex = frame.accumulationPoolIndex;
    tables.accumulation.hashIndex = frame.accumulationHashIndex;
    tables.accumulation.maximumProbe = frame.accumulationMaximumProbe;
    tables.accumulation.hashMask = frame.accumulationHashMask;
    tables.vertexAmounts = frame.vertexAmounts;
    tables.emittingDecals = frame.emittingDecals;
    return frame.decalCount != 0u || frame.accumulationMaximumProbe != 0u || frame.vertexAmounts != 0u;
}

// Phase P4: vertex color channels routed to accumulation amounts (MaterialVertexColorRoute::Accumulation, route 7 in the 4-bit
// channel fields from bit 3 of GPUMaterial::layerFlags; bit 3 of a field inverts it). Red grime, green soot, blue dust, alpha
// wetness (0-2); unrouted channels add nothing. A mesh without vertex colors reads white.
static const uint SURFACE_ACCUMULATION_VERTEX_ROUTE = 7u;

bool SurfaceAccumulationHasVertexAmounts(uint layerFlags)
{
    const uint4 fields = layerFlags >> (3u + uint4(0u, 4u, 8u, 12u));
    return any((fields & 7u) == SURFACE_ACCUMULATION_VERTEX_ROUTE);
}

float4 SurfaceAccumulationVertexAmounts(uint layerFlags, float4 color)
{
    const uint4 fields = layerFlags >> (3u + uint4(0u, 4u, 8u, 12u));
    const float4 value = select((fields & 8u) != 0u, 1.0f - color, color);
    return select((fields & 7u) == SURFACE_ACCUMULATION_VERTEX_ROUTE, saturate(value), 0.0f) * float4(1.0f, 1.0f, 1.0f, 2.0f);
}

// Phase P4: whether a surface in `decalGroups` can change at all this frame: a decal group some visible decal receives on, or an
// accumulation-accepting surface while bricks exist or its material routes vertex colors to amounts (layerFlags: the
// receiver's GPUMaterial::layerFlags).
bool SurfaceAccumulationReceives(SurfaceAccumulationTables tables, uint decalGroups, uint layerFlags)
{
    const bool accepts = (layerFlags & (1u << 29u)) != 0u;
    return (decalGroups & tables.receiverGroups) != 0u || (accepts && tables.accumulation.maximumProbe != 0u) ||
        (accepts && tables.vertexAmounts != 0u && SurfaceAccumulationHasVertexAmounts(layerFlags));
}

// Phase P2: the decal specular weight multiplier the raster primary reads at a pixel (the SurfaceExtras target's x), 1 without
// the target. The caller scales both its specular weight and its dielectric F0 (the BSDF reads either, linear in the weight).
float SurfaceAccumulationExtrasSpecular(uint extrasIndex, uint2 pixel)
{
    [branch]
    if(extrasIndex == DECAL_INDEX_NONE)
    {
        return 1.0f;
    }

    Texture2D<float4> extras = ResourceDescriptorHeap[extrasIndex];
    return extras.Load(int3(pixel, 0)).x;
}

// SurfaceAccumulationSurface.receiverHeight before the first height-blended decal asks for it.
#define SURFACE_ACCUMULATION_HEIGHT_PENDING (-2.0f)

// The surface as the caller has it; the resolve updates the material values in place.
struct SurfaceAccumulationSurface
{
    // The point relative to the camera, and the camera's world position.
    float3 cameraRelativePosition;
    float3 cameraPosition;
    // Unit vectors: the triangle's own normal (oriented like the interpolated normal) and the shading normal.
    float3 geometricNormal;
    float3 shadingNormal;
    float3 baseColor;
    float roughness;
    float metalness;
    // The receiver material's decal groups (MaterialDecalGroup bits).
    uint decalGroups;
    // The cone's world width at the point (RayConeWidthAt); negative: level 0.
    float coneWidth;
    // The receiver's own height-map value at the point (0-1) for height-aware blending, fetched on the first height-blended
    // decal (SURFACE_ACCUMULATION_HEIGHT_PENDING until then); negative: unknown (no height map, or the caller cannot find it),
    // and height-blended decals then cover as if the receiver were flat.
    float receiverHeight;
    // What the includer's SurfaceAccumulationReceiverHeight needs to find it (its own packing; unused without one).
    float4 receiverHeightContext;
    // Multiplies the surface's specular weight (1: unchanged). Every tier; the Glass tier also scales its transmission.
    float specularWeight;
    // Glass tier only (1 elsewhere, untouched): the share of light the glass still transmits.
    float transmission;
    // The material AO (in and out; Primary and Reference tiers only) and the emission decals add (nits, linear; Primary,
    // Reference and hit tiers).
    float occlusion;
    float3 emission;
    // p5-emissive-lights, the path tracer's BSDF-sampled hits only (0 elsewhere): the emission of decal lights (DECAL_LIGHT) is
    // weighted against the light sampling that also reaches them. The hitting vertex's density for the ray (0: no weighting),
    // the hit's distance from it, and the mesh lights' range scale and MIS reference area (PathTraceMeshLightTuning).
    float emissionLightPdf;
    float emissionLightDistance;
    float2 emissionLightTuning;
    // Phase P4: the receiver's accumulation inputs (SurfaceAccumulationMaterialInputs): whether it accepts accumulation and its
    // porosity. The coat's roughness, negative without a coat (then wetness forms no coat of water). The amounts Accumulation
    // decals add at the point (grime, soot, dust, wetness), summed while the decals resolve.
    uint accumulationInputs;
    float coatRoughness;
    float4 decalAmounts;
};

static const uint SURFACE_ACCUMULATION_ACCEPTS = 1u;

// The accumulation inputs from the receiver's GPUMaterial: layerFlags bit 29 (accepts accumulation) and lobeFlags bits 24-31
// (porosity, unorm8).
uint SurfaceAccumulationMaterialInputs(uint layerFlags, uint lobeFlags)
{
    const uint accepts = (layerFlags >> 29u) & 1u;
    return accepts | ((lobeFlags >> 24u) << 8u);
}

// A surface with its glass terms neutral; the caller fills the rest.
SurfaceAccumulationSurface SurfaceAccumulationEmptySurface()
{
    SurfaceAccumulationSurface surface = (SurfaceAccumulationSurface)0;
    surface.coneWidth = -1.0f;
    surface.receiverHeight = SURFACE_ACCUMULATION_HEIGHT_PENDING;
    surface.specularWeight = 1.0f;
    surface.transmission = 1.0f;
    surface.occlusion = 1.0f;
    surface.coatRoughness = -1.0f;
    return surface;
}

// The decal's texture footprint at the point: the cone's width in decal UV, widened by the view's obliquity to the surface.
float SurfaceAccumulationLogFootprint(GPUDecalRecord decal, SurfaceAccumulationSurface surface)
{
    if(!(surface.coneWidth > 0.0f))
    {
        return RAY_CONE_LEVEL_ZERO;
    }

    const float distance = length(surface.cameraRelativePosition);
    const float3 view = distance > 0.0f ? -surface.cameraRelativePosition / distance : surface.geometricNormal;
    const float cosine = max(abs(dot(surface.geometricNormal, view)), SURFACE_ACCUMULATION_MINIMUM_COSINE);
    const float decalSize = sqrt(max(decal.width * decal.height, 1.0e-8f));
    return log2(surface.coneWidth / (cosine * decalSize));
}

// Reoriented normal mapping (Barré-Brisebois and Hill, "Blending in Detail", 2012): the decal's tangent-space normal applied on
// top of the receiver's normal, both expressed in the decal's frame on the surface (tangent, bitangent, geometric normal).
float3 SurfaceAccumulationBlendNormal(float3 receiverNormal, float3 decalNormal, float3 tangent, float3 bitangent,
    float3 geometricNormal)
{
    const float3 receiver = float3(dot(receiverNormal, tangent), dot(receiverNormal, bitangent),
        dot(receiverNormal, geometricNormal));
    const float3 base = receiver + float3(0.0f, 0.0f, 1.0f);
    const float3 detail = decalNormal * float3(-1.0f, -1.0f, 1.0f);
    const float3 blended = base * dot(base, detail) / max(base.z, 1.0e-4f) - detail;
    const float3 world = blended.x * tangent + blended.y * bitangent + blended.z * geometricNormal;
    const float lengthSquared = dot(world, world);
    return lengthSquared > 1.0e-8f && isfinite(lengthSquared) ? world * rsqrt(lengthSquared) : receiverNormal;
}

// Whether the decal can land on the point at all: visible, aimed at one of the receiver's groups, the point inside its box, and
// a blend mode this phase draws.
bool SurfaceAccumulationCovers(GPUDecalRecord decal, SurfaceAccumulationSurface surface)
{
    if((decal.flags & DECAL_VISIBLE) == 0u || (((decal.flags >> DECAL_RECEIVER_SHIFT) & 0xFFu) & surface.decalGroups) == 0u)
    {
        return false;
    }

    // Phase P4: Accumulation decals add amounts, only on surfaces that accept them.
    if((decal.flags & DECAL_BLEND_MODE_MASK) == DECAL_BLEND_ACCUMULATION &&
        (surface.accumulationInputs & SURFACE_ACCUMULATION_ACCEPTS) == 0u)
    {
        return false;
    }

    const float3 local = DecalLocalPosition(decal, surface.cameraRelativePosition, surface.cameraPosition);
    return all(abs(local) <= 0.5f);
}

// Whether a tier applies decal normals, AO and emission (the ray-traced real-time tiers keep their hits' own normals and add
// no decal light: emissive decals are not lights, see Future_Work).
bool SurfaceAccumulationTierHasNormals(uint tier)
{
    return tier == SURFACE_ACCUMULATION_TIER_PRIMARY || tier == SURFACE_ACCUMULATION_TIER_REFERENCE;
}

#ifdef SURFACE_ACCUMULATION_HAS_RECEIVER_HEIGHT
// The includer's: the receiver's height-map value at the surface (0-1, negative when unknown), from receiverHeightContext.
float SurfaceAccumulationReceiverHeight(SurfaceAccumulationSurface surface);
#endif

// Height-aware blending (DC8): the share of the decal's coverage the receiver's relief keeps, full in its low areas and none
// above threshold + softness. The receiver's height is fetched once, by the first height-blended decal at the point.
float SurfaceAccumulationHeightShare(GPUDecalMaterial material, inout SurfaceAccumulationSurface surface)
{
    if((material.flags & DECAL_MATERIAL_HEIGHT_BLEND) == 0u)
    {
        return 1.0f;
    }

    if(surface.receiverHeight == SURFACE_ACCUMULATION_HEIGHT_PENDING)
    {
#ifdef SURFACE_ACCUMULATION_HAS_RECEIVER_HEIGHT
        surface.receiverHeight = SurfaceAccumulationReceiverHeight(surface);
#else
        surface.receiverHeight = -1.0f;
#endif
    }

    const float receiverHeight = surface.receiverHeight;

    if(receiverHeight < 0.0f)
    {
        return 1.0f;
    }

    const float softness = max(material.heightBlendSoftness, 1.0e-3f);
    return 1.0f - smoothstep(material.heightBlendThreshold - softness, material.heightBlendThreshold + softness,
        receiverHeight);
}

// p5-emissive-lights: the MIS weight of a decal light's emission at a BSDF-sampled hit, w = q / (q + p), as
// PathTraceMeshLightHitWeight weighs a mesh light's: q the hitting vertex's density for the ray, p the light sampling proxy
// density (PathTraceMeshLightMisDensity) at the hit. 1 beyond the light's range, where light sampling never takes it. The
// range uses the decal's emission factor (material emission x emission opacity x decal opacity), as its light record does.
float SurfaceAccumulationDecalLightWeight(GPUDecalMaterial material, GPUDecalRecord decal, SurfaceAccumulationSurface surface)
{
    const float3 emissionFactor = max(material.emission, 0.0f) * saturate(material.emissionOpacity) * saturate(decal.opacity);
    const float range = surface.emissionLightTuning.x *
        sqrt(max(dot(emissionFactor, WorkingLuminanceWeights), 0.0f));

    if(!(surface.emissionLightDistance < range))
    {
        return 1.0f;
    }

    // The ray arrives along cameraRelativePosition (the path tracer passes the ray's unit direction).
    const float cosine = abs(dot(surface.geometricNormal, surface.cameraRelativePosition));
    const float lightDensity = surface.emissionLightDistance * surface.emissionLightDistance /
        max(cosine * surface.emissionLightTuning.y, 1.0e-12f);
    return surface.emissionLightPdf / (surface.emissionLightPdf + lightDensity);
}

// Applies one decal that covers the point (SurfaceAccumulationCovers); true when it changed the surface.
bool SurfaceAccumulationApplyDecal(uint tier, SurfaceAccumulationTables tables, GPUDecalRecord decal, SamplerState decalSampler,
    inout SurfaceAccumulationSurface surface)
{
    const float3 local = DecalLocalPosition(decal, surface.cameraRelativePosition, surface.cameraPosition);

    // Angle fade: the receiver's own plane against the direction the decal projects from. A back face (a wall's far side) gets
    // nothing.
    const float facing = dot(surface.geometricNormal, decal.projection);
    const float angleRange = max(decal.angleFadeCosStart - decal.angleFadeCosEnd, 1.0e-4f);
    const float angleFade = saturate((facing - decal.angleFadeCosEnd) / angleRange);
    // Depth fade: each end of the box fades over depthFade of its depth.
    const float depthFade = decal.depthFade > 0.0f ? saturate((0.5f - abs(local.z)) / decal.depthFade) : 1.0f;
    const float weight = saturate(decal.opacity) * angleFade * depthFade;

    if(!(weight > 0.0f))
    {
        return false;
    }

    const uint blendMode = decal.flags & DECAL_BLEND_MODE_MASK;
    const float logFootprint = SurfaceAccumulationLogFootprint(decal, surface);

    // Paint canvases: the tile's texture holds the amounts (volume units: wetness 255 is 2). Every tier reads them; a cone wider
    // than a texel reads a coarser level (the tile is 1 m of 512 texels, so level = footprint + 9), never skips the tile.
    if((decal.flags & DECAL_CANVAS) != 0u)
    {
        Texture2D<float4> canvasTexture = ResourceDescriptorHeap[NonUniformResourceIndex(decal.materialRow)];
        const float level = min(RayConeTextureLevel(512u, 512u, logFootprint), 9.0f);
        // Stay half a texel inside the tile at the coarser level read, so no neighbouring texel's border clamps in.
        const float halfTexel = 0.5f / float(512u >> uint(ceil(level)));
        const float2 canvasUV = clamp(float2(local.x + 0.5f, 0.5f - local.y), halfTexel, 1.0f - halfTexel);
        const float4 amounts = canvasTexture.SampleLevel(decalSampler, canvasUV, level) * float4(1.0f, 1.0f, 1.0f, 2.0f);

        if(!any(amounts > 0.0f))
        {
            return false;
        }

        surface.decalAmounts += weight * amounts;
        return true;
    }
    // A cone wider than the decal sees it only as an average smear; the real-time ray-traced tiers leave it out, except at the
    // hit tier its emission (p5-emissive-lights): its texture's coarsest levels are that average, and a bounce ray that left
    // out a glowing decal would leave its light out.
    const bool wideCone = (tier == SURFACE_ACCUMULATION_TIER_HIT || tier == SURFACE_ACCUMULATION_TIER_GLASS) &&
        logFootprint > 0.0f;

    if(wideCone && tier != SURFACE_ACCUMULATION_TIER_HIT)
    {
        return false;
    }

    // Phase P2: the decal material's finest footprint, for its textures' mip streaming (the real-time hit tier reads coarser
    // than the raster primary and glass, which it never needs to drive). Level-zero reads do not drive it, as at material hits.
    if(tier != SURFACE_ACCUMULATION_TIER_HIT)
    {
        MipFeedbackRecordDecal(decal.materialRow, RayConeLevelZero(logFootprint) ? 1000.0f : logFootprint);
    }

    StructuredBuffer<GPUDecalMaterial> materials = ResourceDescriptorHeap[tables.materialBufferIndex];
    const GPUDecalMaterial material = materials[decal.materialRow];

    if(wideCone && (material.flags & DECAL_MATERIAL_EMISSION) == 0u)
    {
        return false;
    }

    const float2 uv = float2(local.x + 0.5f, 0.5f - local.y);

    float4 color = float4(1.0f, 1.0f, 1.0f, 1.0f);

    if(material.colorTexture != DECAL_TEXTURE_NONE)
    {
        Texture2D<float4> colorTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.colorTexture)];
        color = RayConeSample(colorTexture, decalSampler, uv, logFootprint);
        color.rgb = WorkingFromAsset(color.rgb);
    }

    // The decal's coverage at the point; a NormalOnly decal without a color texture covers its whole box.
    const float coverage = saturate(color.a) * weight * SurfaceAccumulationHeightShare(material, surface);

    if(!(coverage > 0.0f))
    {
        return false;
    }

    // Phase P4: an Accumulation decal adds its amounts; the contract applies them after every decal.
    if(blendMode == DECAL_BLEND_ACCUMULATION)
    {
        surface.decalAmounts += coverage * max(material.accumulation, 0.0f);
        return true;
    }

    const bool fullTier = SurfaceAccumulationTierHasNormals(tier);

    // Emission (nits) adds on top of whatever the decal does to the material; an Emissive decal does nothing else. The hit tier
    // too (p5-emissive-lights): bounce rays see the decals' glow.
    if((fullTier || tier == SURFACE_ACCUMULATION_TIER_HIT) && (material.flags & DECAL_MATERIAL_EMISSION) != 0u)
    {
        float3 emission = material.emission;

        if(material.emissionTexture != DECAL_TEXTURE_NONE)
        {
            Texture2D<float4> emissionTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.emissionTexture)];
            emission *= WorkingFromAsset(RayConeSample(emissionTexture, decalSampler, uv, logFootprint).rgb);
        }

        float lightWeight = 1.0f;

        if((decal.flags & DECAL_LIGHT) != 0u && surface.emissionLightPdf > 0.0f)
        {
            lightWeight = SurfaceAccumulationDecalLightWeight(material, decal, surface);
        }

        surface.emission += emission * coverage * saturate(material.emissionOpacity) * lightWeight;
    }

    if(blendMode == DECAL_BLEND_EMISSIVE || wideCone)
    {
        return true;
    }

    // The specular weight: a multiplier, so Paint and Multiply both only ever dull.
    if((material.flags & DECAL_MATERIAL_SPECULAR) != 0u)
    {
        surface.specularWeight *= lerp(1.0f, saturate(material.specular), coverage * saturate(material.specularOpacity));
    }

    float decalRoughness = material.roughness;
    float decalMetalness = material.metalness;
    float decalOcclusion = 1.0f;
    // The ARM texture ("mask" in the file) only when something reads it (the real-time ray-traced tiers apply no AO): a
    // color-only decal at a hit costs one texture read. Packed and applied as regular materials' ARM (PathTraceReference.hlsl,
    // MaterialPreview.hlsl): R ambient occlusion, G roughness and B metallic, the last two scaling the material's constants.
    const bool maskRead = material.roughnessOpacity > 0.0f || material.metalnessOpacity > 0.0f ||
        (fullTier && material.aoOpacity > 0.0f);

    if(material.maskTexture != DECAL_TEXTURE_NONE && maskRead)
    {
        Texture2D<float4> maskTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.maskTexture)];
        const float3 arm = RayConeSample(maskTexture, decalSampler, uv, logFootprint).rgb;
        decalOcclusion = arm.r;
        decalRoughness = saturate(material.roughness * arm.g);
        decalMetalness = saturate(material.metalness * arm.b);
    }

    const float3 decalColor = color.rgb * material.color;
    const float colorAmount = coverage * saturate(material.colorOpacity);
    const float roughnessAmount = coverage * saturate(material.roughnessOpacity);
    const float metalnessAmount = coverage * saturate(material.metalnessOpacity);

    const float occlusionAmount = coverage * saturate(material.aoOpacity);

    if(blendMode == DECAL_BLEND_PAINT)
    {
        surface.baseColor = lerp(surface.baseColor, decalColor, colorAmount);
        surface.roughness = lerp(surface.roughness, decalRoughness, roughnessAmount);
        surface.metalness = lerp(surface.metalness, decalMetalness, metalnessAmount);
        surface.occlusion = fullTier ? lerp(surface.occlusion, decalOcclusion, occlusionAmount) : surface.occlusion;
    }
    else if(blendMode == DECAL_BLEND_MULTIPLY)
    {
        // Grime and stains darken and roughen what is there; they never make it shinier.
        surface.baseColor *= lerp(float3(1.0f, 1.0f, 1.0f), decalColor, colorAmount);
        surface.roughness = lerp(surface.roughness, max(surface.roughness, decalRoughness), roughnessAmount);
        surface.metalness = lerp(surface.metalness, surface.metalness * decalMetalness, metalnessAmount);
        surface.occlusion *= fullTier ? lerp(1.0f, decalOcclusion, occlusionAmount) : 1.0f;
    }

    if(tier == SURFACE_ACCUMULATION_TIER_GLASS)
    {
        // Paint is opaque: it blocks transmission where it covers. A stain lets through what its color passes and dulls the
        // glass's reflection as much as it darkens.
        if(blendMode == DECAL_BLEND_PAINT)
        {
            surface.transmission *= 1.0f - colorAmount;
        }
        else if(blendMode == DECAL_BLEND_MULTIPLY)
        {
            const float passed = saturate(dot(decalColor, WorkingLuminanceWeights));
            surface.transmission *= lerp(1.0f, passed, colorAmount);
            surface.specularWeight *= lerp(1.0f, passed, colorAmount);
        }
    }

    if(fullTier && material.normalTexture != DECAL_TEXTURE_NONE)
    {
        Texture2D<float4> normalTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.normalTexture)];
        const float2 normalXY = (RayConeSample(normalTexture, decalSampler, uv, logFootprint).rg * 2.0f - 1.0f) *
            material.normalStrength;
        const float3 decalNormal = float3(normalXY, sqrt(saturate(1.0f - dot(normalXY, normalXY))));

        // The decal's frame on the surface: its X projected into the receiver's plane (U), and the normal cross that (V up,
        // OpenGL green).
        const float3 normal = surface.geometricNormal;
        float3 tangent = decal.axisX - normal * dot(normal, decal.axisX);
        const float tangentLengthSquared = dot(tangent, tangent);

        if(tangentLengthSquared > 1.0e-12f)
        {
            tangent *= rsqrt(tangentLengthSquared);
            const float3 bitangent = cross(normal, tangent);
            const float3 blended = SurfaceAccumulationBlendNormal(surface.shadingNormal, decalNormal, tangent, bitangent, normal);
            const float3 mixed = lerp(surface.shadingNormal, blended, coverage * saturate(material.normalOpacity));
            const float mixedLengthSquared = dot(mixed, mixed);
            surface.shadingNormal = mixedLengthSquared > 1.0e-8f ? mixed * rsqrt(mixedLengthSquared) : surface.shadingNormal;
        }
    }

    return true;
}

// The entry'th of up to four decal indices kept in a vector (no indexable local arrays in ray-tracing shaders).
uint SurfaceAccumulationChosen(uint4 chosen, uint entry)
{
    return entry == 0u ? chosen.x : (entry == 1u ? chosen.y : (entry == 2u ? chosen.z : chosen.w));
}

void SurfaceAccumulationChoose(inout uint4 chosen, uint entry, uint decalIndex)
{
    chosen.x = entry == 0u ? decalIndex : chosen.x;
    chosen.y = entry == 1u ? decalIndex : chosen.y;
    chosen.z = entry == 2u ? decalIndex : chosen.z;
    chosen.w = entry == 3u ? decalIndex : chosen.w;
}

// The slot of the point's cell in one hash, or DECAL_INDEX_NONE. maximumProbe 0: an empty hash.
uint SurfaceAccumulationFindCell(uint cellBufferIndex, uint hashMask, uint maximumProbe, uint2 key)
{
    [branch]
    if(maximumProbe == 0u)
    {
        return DECAL_INDEX_NONE;
    }

    StructuredBuffer<GPUDecalCell> cells = ResourceDescriptorHeap[cellBufferIndex];
    return DecalCellFind(cells, key, hashMask, maximumProbe);
}

// A cell's entry read straight from its slot (the cell is never copied whole: two cells would hold 40 registers).
uint SurfaceAccumulationCellEntry(StructuredBuffer<GPUDecalCell> cells, uint slot, uint entry)
{
    const uint4 row = cells[slot].indices[entry >> 3u];
    const uint pair = (entry & 4u) != 0u ? ((entry & 2u) != 0u ? row.w : row.z) : ((entry & 2u) != 0u ? row.y : row.x);
    return (entry & 1u) != 0u ? (pair >> 16u) : (pair & 0xFFFFu);
}

// Applies one cell's covering decals, lowest priority first (the cell lists them highest first). Primary and Reference only.
bool SurfaceAccumulationApplyCell(uint tier, SurfaceAccumulationTables tables, uint cellBufferIndex, uint slot,
    SamplerState decalSampler, inout SurfaceAccumulationSurface surface)
{
    StructuredBuffer<GPUDecalCell> cells = ResourceDescriptorHeap[cellBufferIndex];
    StructuredBuffer<GPUDecalRecord> records = ResourceDescriptorHeap[tables.recordBufferIndex];
    const uint count = min(cells[slot].count, DECALS_PER_CELL);
    bool changed = false;

    for(uint entry = count; entry > 0u; --entry)
    {
        const GPUDecalRecord decal = records[SurfaceAccumulationCellEntry(cells, slot, entry - 1u)];

        if(SurfaceAccumulationCovers(decal, surface))
        {
            changed = SurfaceAccumulationApplyDecal(tier, tables, decal, decalSampler, surface) || changed;
        }
    }

    return changed;
}

#ifdef SURFACE_ACCUMULATION_WAVE_CELLS
// Phase P4 (compute shaders that define SURFACE_ACCUMULATION_WAVE_CELLS, the raster primary's resolve): the cell's decals tested
// once per wave instead of once per pixel. The wave's lanes in the same cell share its list; each lane tests one entry's box
// against the bounds of those lanes' points (a conservative box-against-box test), and every lane then walks only the entries
// that passed, with the exact per-pixel test. Lanes in other cells take later rounds. Same decals, same order, same result as
// SurfaceAccumulationApplyCell. Lanes whose cell lists at most SURFACE_ACCUMULATION_WAVE_MINIMUM decals (sparse streets, where a
// wave spans many cells) test their own list per pixel instead.
static const uint SURFACE_ACCUMULATION_WAVE_MINIMUM = 8u;

bool SurfaceAccumulationApplyCellWave(uint tier, SurfaceAccumulationTables tables, uint cellBufferIndex, uint slot,
    SamplerState decalSampler, inout SurfaceAccumulationSurface surface)
{
    StructuredBuffer<GPUDecalCell> cells = ResourceDescriptorHeap[cellBufferIndex];
    StructuredBuffer<GPUDecalRecord> records = ResourceDescriptorHeap[tables.recordBufferIndex];
    if(cells[slot].count <= SURFACE_ACCUMULATION_WAVE_MINIMUM)
    {
        return SurfaceAccumulationApplyCell(tier, tables, cellBufferIndex, slot, decalSampler, surface);
    }

    const float3 lanePoint = surface.cameraRelativePosition;
    bool remaining = true;
    bool changed = false;

    while(WaveActiveAnyTrue(remaining))
    {
        // Stage 1: this round's cell (the smallest slot among the lanes still waiting) and its lanes' bounds.
        const uint roundSlot = WaveActiveMin(remaining ? slot : 0xFFFFFFFFu);
        const bool mine = remaining && slot == roundSlot;
        const float3 low = WaveActiveMin(mine ? lanePoint : float3(1.0e30f, 1.0e30f, 1.0e30f));
        const float3 high = WaveActiveMax(mine ? lanePoint : float3(-1.0e30f, -1.0e30f, -1.0e30f));
        const float3 boundsCentre = (low + high) * 0.5f;
        const float3 boundsExtent = (high - low) * 0.5f;
        const uint count = min(cells[roundSlot].count, DECALS_PER_CELL);

        // Stage 2: one entry per active lane against the bounds; a bit per entry that may cover some lane's point. Entries go to
        // the active lanes by rank, not by lane index: lanes that left for the short per-pixel walk (a neighbouring cell with
        // few decals) are inactive here, and an entry given to one of them would never be tested (a decal then went missing in
        // a strip along the cell boundary).
        uint passed = 0u;
        const uint activeRank = WavePrefixCountBits(true);
        const uint activeCount = WaveActiveCountBits(true);

        for(uint first = 0u; first < count; first += activeCount)
        {
            const uint entry = first + activeRank;
            uint bit = 0u;

            if(entry < count)
            {
                const GPUDecalRecord decal = records[SurfaceAccumulationCellEntry(cells, roundSlot, entry)];
                const float3 local = DecalLocalPosition(decal, boundsCentre, surface.cameraPosition);
                const float3 reach = float3(dot(abs(decal.axisX), boundsExtent), dot(abs(decal.axisY), boundsExtent),
                    dot(abs(decal.axisZ), boundsExtent));
                bit = (decal.flags & DECAL_VISIBLE) != 0u && all(abs(local) <= 0.5f + reach) ? 1u << entry : 0u;
            }

            passed |= WaveActiveBitOr(bit);
        }

        // Stage 3: the round's lanes apply the passed entries, lowest priority (last entry) first.
        if(mine)
        {
            while(passed != 0u)
            {
                const uint entry = firstbithigh(passed);
                passed &= ~(1u << entry);
                const GPUDecalRecord decal = records[SurfaceAccumulationCellEntry(cells, slot, entry)];

                if(SurfaceAccumulationCovers(decal, surface))
                {
                    changed = SurfaceAccumulationApplyDecal(tier, tables, decal, decalSampler, surface) || changed;
                }
            }

            remaining = false;
        }
    }

    return changed;
}
#endif

// Collects a cell's covering decals, highest priority first, until SURFACE_ACCUMULATION_HIT_DECALS are chosen. Decals smaller
// than the cone (SurfaceAccumulationApplyDecal leaves them out at these tiers) take no place, before any of their reads, but
// at the hit tier an emitting one (p5-emissive-lights: its glow, which it then applies alone).
void SurfaceAccumulationChooseFromCell(uint tier, SurfaceAccumulationTables tables, uint cellBufferIndex, uint slot,
    SurfaceAccumulationSurface surface, inout uint4 chosen, inout uint chosenCount)
{
    StructuredBuffer<GPUDecalCell> cells = ResourceDescriptorHeap[cellBufferIndex];
    StructuredBuffer<GPUDecalRecord> records = ResourceDescriptorHeap[tables.recordBufferIndex];
    StructuredBuffer<GPUDecalMaterial> materials = ResourceDescriptorHeap[tables.materialBufferIndex];
    const uint count = min(cells[slot].count, DECALS_PER_CELL);

    for(uint entry = 0u; entry < count && chosenCount < SURFACE_ACCUMULATION_HIT_DECALS; ++entry)
    {
        const uint decalIndex = SurfaceAccumulationCellEntry(cells, slot, entry);
        const GPUDecalRecord decal = records[decalIndex];

        if(!SurfaceAccumulationCovers(decal, surface))
        {
            continue;
        }

        // Paint canvases are always chosen (a wide cone reads a coarser level) and have no material row.
        const bool chosenDecal = (decal.flags & DECAL_CANVAS) != 0u || !(SurfaceAccumulationLogFootprint(decal, surface) > 0.0f) ||
            (tier == SURFACE_ACCUMULATION_TIER_HIT && (materials[decal.materialRow].flags & DECAL_MATERIAL_EMISSION) != 0u);

        if(chosenDecal)
        {
            SurfaceAccumulationChoose(chosen, chosenCount, decalIndex);
            ++chosenCount;
        }
    }
}

// Applies the decals of the point's cell, lowest priority first, so higher priorities draw over lower ones; the dynamic hash's
// decals (phase P2: attached and runtime decals) draw over the world hash's. Primary and Reference apply every covering decal;
// Hit and Glass the SURFACE_ACCUMULATION_HIT_DECALS highest-priority ones (dynamic first). Returns whether anything changed.
bool SurfaceAccumulationResolveDecals(uint tier, SurfaceAccumulationTables tables, SamplerState decalSampler,
    inout SurfaceAccumulationSurface surface)
{
    const float3 position = surface.cameraPosition + surface.cameraRelativePosition;
    uint2 key;

    if(!DecalCellKey(int3(floor(position)), key))
    {
        return false;
    }

    const uint worldSlot = SurfaceAccumulationFindCell(tables.cellBufferIndex, tables.hashMask, tables.maximumProbe, key);
    const uint dynamicSlot = SurfaceAccumulationFindCell(tables.dynamicCellBufferIndex, tables.dynamicHashMask,
        tables.dynamicMaximumProbe, key);
    const bool inWorld = worldSlot != DECAL_INDEX_NONE;
    const bool inDynamic = dynamicSlot != DECAL_INDEX_NONE;

    if(!inWorld && !inDynamic)
    {
        return false;
    }

    bool changed = false;

    if(SurfaceAccumulationTierHasNormals(tier))
    {
        if(inWorld)
        {
#ifdef SURFACE_ACCUMULATION_WAVE_CELLS
            changed = SurfaceAccumulationApplyCellWave(tier, tables, tables.cellBufferIndex, worldSlot, decalSampler, surface);
#else
            changed = SurfaceAccumulationApplyCell(tier, tables, tables.cellBufferIndex, worldSlot, decalSampler, surface);
#endif
        }

        if(inDynamic)
        {
            changed = SurfaceAccumulationApplyCell(tier, tables, tables.dynamicCellBufferIndex, dynamicSlot, decalSampler,
                surface) || changed;
        }

        return changed;
    }

    // Stage 1: the highest-priority covering decals, first to last (the dynamic ones draw on top, so they come first).
    uint4 chosen = uint4(0u, 0u, 0u, 0u);
    uint chosenCount = 0u;

    if(inDynamic)
    {
        SurfaceAccumulationChooseFromCell(tier, tables, tables.dynamicCellBufferIndex, dynamicSlot, surface, chosen, chosenCount);
    }

    if(inWorld)
    {
        SurfaceAccumulationChooseFromCell(tier, tables, tables.cellBufferIndex, worldSlot, surface, chosen, chosenCount);
    }

    // Stage 2: applied lowest priority first.
    StructuredBuffer<GPUDecalRecord> records = ResourceDescriptorHeap[tables.recordBufferIndex];

    for(uint applied = chosenCount; applied > 0u; --applied)
    {
        const GPUDecalRecord decal = records[SurfaceAccumulationChosen(chosen, applied - 1u)];
        changed = SurfaceAccumulationApplyDecal(tier, tables, decal, decalSampler, surface) || changed;
    }

    return changed;
}

// p5-emissive-lights cost pass: the emission alone of the decals covering a point, for a path's last hit (the depth limit and
// SHARC's end), which builds no surface. Only decals whose material emits are applied (all of them, in any order: emission only
// adds); the accumulation contract and every other decal are skipped. surface.emission receives the sum.
void SurfaceAccumulationResolveDecalEmission(uint tier, SurfaceAccumulationTables tables, SamplerState decalSampler,
    inout SurfaceAccumulationSurface surface)
{
    const float3 position = surface.cameraPosition + surface.cameraRelativePosition;
    uint2 key;

    if(!DecalCellKey(int3(floor(position)), key))
    {
        return;
    }

    StructuredBuffer<GPUDecalRecord> records = ResourceDescriptorHeap[tables.recordBufferIndex];
    StructuredBuffer<GPUDecalMaterial> materials = ResourceDescriptorHeap[tables.materialBufferIndex];
    const uint cellBuffers[2] = {tables.cellBufferIndex, tables.dynamicCellBufferIndex};
    const uint slots[2] = {SurfaceAccumulationFindCell(tables.cellBufferIndex, tables.hashMask, tables.maximumProbe, key),
        SurfaceAccumulationFindCell(tables.dynamicCellBufferIndex, tables.dynamicHashMask, tables.dynamicMaximumProbe, key)};

    [unroll]
    for(uint table = 0u; table < 2u; ++table)
    {
        if(slots[table] == DECAL_INDEX_NONE)
        {
            continue;
        }

        StructuredBuffer<GPUDecalCell> cells = ResourceDescriptorHeap[cellBuffers[table]];

        // Cells listing no glowing decal (most of them) end here, before any record is read.
        if((cells[slots[table]].flags & DECAL_CELL_EMITS) == 0u)
        {
            continue;
        }

        const uint count = min(cells[slots[table]].count, DECALS_PER_CELL);

        for(uint entry = 0u; entry < count; ++entry)
        {
            const GPUDecalRecord decal = records[SurfaceAccumulationCellEntry(cells, slots[table], entry)];

            // The blend mode first: Accumulation decals (paint canvases among them) have no glow, and a canvas no material row.
            if((decal.flags & DECAL_BLEND_MODE_MASK) == DECAL_BLEND_ACCUMULATION ||
                (materials[decal.materialRow].flags & DECAL_MATERIAL_EMISSION) == 0u || !SurfaceAccumulationCovers(decal, surface))
            {
                continue;
            }

            SurfaceAccumulationApplyDecal(tier, tables, decal, decalSampler, surface);
        }
    }
}

// Phase P4: a lattice point's pseudo-random value (0-1).
float SurfaceAccumulationLatticeValue(int3 lattice)
{
    const uint hash = DecalHashMix(uint(lattice.x) * 0x8DA6B343u ^ DecalHashMix(uint(lattice.y) * 0xD8163841u ^
        uint(lattice.z) * 0xCB1AB31Fu));
    return float(hash >> 8u) / 16777216.0f;
}

// Phase P4: value noise in world space (0-1), smooth between lattice points 1/frequency apart; breaks up the edges of deposits.
float SurfaceAccumulationNoise(float3 position, float frequency)
{
    const float3 scaled = position * frequency;
    const float3 cell = floor(scaled);
    const float3 fraction = scaled - cell;
    const float3 smoothed = fraction * fraction * (3.0f - 2.0f * fraction);
    const int3 base = int3(cell);
    const float x00 = lerp(SurfaceAccumulationLatticeValue(base), SurfaceAccumulationLatticeValue(base + int3(1, 0, 0)),
        smoothed.x);
    const float x10 = lerp(SurfaceAccumulationLatticeValue(base + int3(0, 1, 0)),
        SurfaceAccumulationLatticeValue(base + int3(1, 1, 0)), smoothed.x);
    const float x01 = lerp(SurfaceAccumulationLatticeValue(base + int3(0, 0, 1)),
        SurfaceAccumulationLatticeValue(base + int3(1, 0, 1)), smoothed.x);
    const float x11 = lerp(SurfaceAccumulationLatticeValue(base + int3(0, 1, 1)),
        SurfaceAccumulationLatticeValue(base + int3(1, 1, 1)), smoothed.x);
    return lerp(lerp(x00, x10, smoothed.y), lerp(x01, x11, smoothed.y), smoothed.z);
}

// Phase P4: a deposit's coverage from its amount, broken up by the detail mask (0-1): thin deposits gather in patches, thick
// ones cover.
float SurfaceAccumulationCoverage(float amount, float detail)
{
    return saturate(amount * (0.6f + 0.8f * detail) - (1.0f - saturate(amount * 2.0f)) * 0.15f);
}

float3 SurfaceAccumulationTowardGeometric(float3 shadingNormal, float3 geometricNormal, float amount)
{
    const float3 mixed = lerp(shadingNormal, geometricNormal, saturate(amount));
    const float lengthSquared = dot(mixed, mixed);
    return lengthSquared > 1.0e-8f ? mixed * rsqrt(lengthSquared) : geometricNormal;
}

// Phase P4: the accumulation contract (§8.2) on the surface, after its decals: dry deposits, then wetness, then snow and ice.
// Returns whether it changed anything.
bool SurfaceAccumulationApplyAmounts(uint tier, SurfaceAccumulationTables tables, inout SurfaceAccumulationSurface surface)
{
    if((surface.accumulationInputs & SURFACE_ACCUMULATION_ACCEPTS) == 0u)
    {
        return false;
    }

    // Stage 1: the amounts, from the volume and the Accumulation decals.
    const float3 position = surface.cameraPosition + surface.cameraRelativePosition;
    float4 dry = surface.decalAmounts;
    float2 frozen = float2(0.0f, 0.0f);

    [branch]
    if(tables.accumulation.maximumProbe != 0u)
    {
        float4 volumeDry;
        float2 volumeFrozen;

        if(AccumulationSample(tables.accumulation, position, volumeDry, volumeFrozen))
        {
            dry += volumeDry;
            frozen = volumeFrozen;
        }
    }

    if(!any(dry > 1.0e-3f) && !any(frozen > 1.0e-3f))
    {
        return false;
    }

    const bool fullTier = SurfaceAccumulationTierHasNormals(tier);
    const float porosity = float((surface.accumulationInputs >> 8u) & 0xFFu) / 255.0f;
    const float upFacing = surface.geometricNormal.y;
    // Two octaves of world-space detail (16 cm and 5 cm).
    const float detail = SurfaceAccumulationNoise(position, 6.0f) * 0.65f + SurfaceAccumulationNoise(position, 19.0f) * 0.35f;

    // Stage 2: grime darkens and tints, roughens and occludes.
    const float grime = SurfaceAccumulationCoverage(min(dry.x, 1.0f), detail);
    surface.baseColor *= lerp(float3(1.0f, 1.0f, 1.0f), WorkingFromAsset(float3(0.42f, 0.37f, 0.30f)), grime);
    surface.roughness = lerp(surface.roughness, max(surface.roughness, 0.8f), grime);
    surface.metalness *= 1.0f - 0.6f * grime;
    surface.occlusion *= fullTier ? 1.0f - 0.35f * grime : 1.0f;

    // Soot: near black, rough, little specular.
    const float soot = SurfaceAccumulationCoverage(min(dry.y, 1.0f), 1.0f - detail);
    surface.baseColor = lerp(surface.baseColor, WorkingFromAsset(float3(0.025f, 0.023f, 0.021f)), soot);
    surface.roughness = lerp(surface.roughness, 0.92f, soot);
    surface.metalness *= 1.0f - soot;
    surface.specularWeight *= 1.0f - 0.7f * soot;

    // Dust settles on what faces up.
    const float dust = SurfaceAccumulationCoverage(min(dry.z, 1.0f), detail) * saturate(0.3f + 0.7f * upFacing);
    surface.baseColor = lerp(surface.baseColor, WorkingFromAsset(float3(0.52f, 0.47f, 0.40f)), dust);
    surface.roughness = lerp(surface.roughness, 0.88f, dust);
    surface.metalness *= 1.0f - dust;
    surface.specularWeight *= 1.0f - 0.5f * dust;

    if(tier == SURFACE_ACCUMULATION_TIER_GLASS)
    {
        // Deposits on glass block light as they cover it. The light they block is theirs: the glass's opaque base takes the
        // deposits' own color (soot near black, grime brown, dust tan), not the glass's base color (often white), which
        // would turn a thin deposit's blocked share into a pale film around it.
        const float3 blockedShares = float3(0.7f * grime, 0.95f * soot, 0.8f * dust);
        surface.transmission *= (1.0f - blockedShares.x) * (1.0f - blockedShares.y) * (1.0f - blockedShares.z);
        const float blockedSum = blockedShares.x + blockedShares.y + blockedShares.z;

        if(blockedSum > 1.0e-4f)
        {
            surface.baseColor = (blockedShares.x * WorkingFromAsset(float3(0.42f, 0.37f, 0.30f)) + blockedShares.y * WorkingFromAsset(float3(0.025f, 0.023f, 0.021f)) +
                blockedShares.z * WorkingFromAsset(float3(0.52f, 0.47f, 0.40f))) / blockedSum;
        }
    }

    // Stage 3: wetness. Porous surfaces darken (water fills their pores); every surface turns smoother. Above 1, water stands in
    // the receiver's low areas on surfaces that face up: a flat mirror of water.
    const float wetness = dry.w;
    const float damp = saturate(wetness) * (0.75f + 0.5f * detail);
    surface.baseColor *= lerp(1.0f, lerp(1.0f, 0.4f, porosity), saturate(damp));
    surface.roughness = lerp(surface.roughness, 0.05f, saturate(damp) * lerp(0.9f, 0.6f, porosity));

    if(surface.coatRoughness >= 0.0f)
    {
        surface.coatRoughness = lerp(surface.coatRoughness, 0.02f, saturate(damp));
    }

    [branch]
    if(wetness > 1.0f && upFacing > 0.7f)
    {
        const float waterLevel = saturate(wetness - 1.0f);

        if(surface.receiverHeight == SURFACE_ACCUMULATION_HEIGHT_PENDING)
        {
#ifdef SURFACE_ACCUMULATION_HAS_RECEIVER_HEIGHT
            surface.receiverHeight = SurfaceAccumulationReceiverHeight(surface);
#else
            surface.receiverHeight = -1.0f;
#endif
        }

        const float height = surface.receiverHeight >= 0.0f ? surface.receiverHeight : 0.5f;
        const float puddle = saturate((waterLevel + 0.15f * (detail - 0.5f) - height) * 10.0f + 0.5f) *
            saturate((upFacing - 0.7f) * 5.0f);
        surface.roughness = lerp(surface.roughness, 0.02f, puddle);
        surface.metalness *= 1.0f - puddle;
        surface.specularWeight = lerp(surface.specularWeight, 1.0f, puddle);

        if(fullTier)
        {
            surface.shadingNormal = SurfaceAccumulationTowardGeometric(surface.shadingNormal, surface.geometricNormal, puddle);
        }
    }

    // Stage 4: snow, on what faces up (thin snow in patches), then ice: smooth, a little whiter, more specular.
    const float snow = SurfaceAccumulationCoverage(saturate(frozen.x * 4.0f), detail) * saturate((upFacing + 0.2f) * 2.0f);
    surface.baseColor = lerp(surface.baseColor, WorkingFromAsset(float3(0.88f, 0.89f, 0.92f)), snow);
    surface.roughness = lerp(surface.roughness, 0.75f, snow);
    surface.metalness *= 1.0f - snow;
    surface.specularWeight = lerp(surface.specularWeight, 1.0f, snow);
    surface.occlusion = fullTier ? lerp(surface.occlusion, 1.0f, snow) : surface.occlusion;

    if(fullTier)
    {
        surface.shadingNormal = SurfaceAccumulationTowardGeometric(surface.shadingNormal, surface.geometricNormal, snow);
    }

    const float ice = saturate(frozen.y) * (1.0f - snow);
    surface.baseColor = lerp(surface.baseColor, surface.baseColor * 0.8f + 0.18f, 0.35f * ice);
    surface.roughness = lerp(surface.roughness, 0.03f, ice);
    surface.specularWeight *= 1.0f + 0.25f * ice;

    if(tier == SURFACE_ACCUMULATION_TIER_GLASS)
    {
        surface.transmission *= 1.0f - snow;
    }

    return true;
}

// Applies the decals of the point's cell (SurfaceAccumulationResolveDecals), then, phase P4, its accumulation. Returns whether
// anything changed.
bool SurfaceAccumulationResolve(uint tier, SurfaceAccumulationTables tables, SamplerState decalSampler,
    inout SurfaceAccumulationSurface surface)
{
    bool changed = false;

    [branch]
    if(tables.decalCount != 0u)
    {
        changed = SurfaceAccumulationResolveDecals(tier, tables, decalSampler, surface);
    }

    return SurfaceAccumulationApplyAmounts(tier, tables, surface) || changed;
}

#endif
