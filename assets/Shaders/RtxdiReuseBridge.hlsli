#ifndef ENGINE_RTXDI_REUSE_BRIDGE
#define ENGINE_RTXDI_REUSE_BRIDGE

// RTXDI's application-bridge callbacks for ReSTIR GI's temporal and spatial reuse. Included after
// RtxdiApplicationBridge.hlsli by the direct pass's GI reuse stages (PATH_TRACE_RTXDI_STAGE 8 and 9) only. ReSTIR DI reuses
// nothing; its callbacks were removed on 2026-12-20.
//
// The includer provides, before including this file:
//   RAB_Surface RtxdiBridgeLoadSurface(int2 pixel, bool previousFrame);  (invalid outside the view or background)
//   #define RTXDI_NEIGHBOR_OFFSETS_BUFFER   (a Buffer<float2>)

struct RAB_Material
{
    // The material's optional-lobe set (GPUMaterial::lobeFlags): coated, fuzzy or filmed surfaces pair only with alike.
    uint lobeFlags;
    float roughness;
    float metallic;
};

RAB_Material RAB_GetMaterial(RAB_Surface surface)
{
    RAB_Material material;
    // Without the layer-map presence bits: a map does not change which lobes a surface has. Nor does porosity (the top byte,
    // surface accumulation's input).
    material.lobeFlags = surface.surface.material.lobeFlags & ~GPU_MATERIAL_MAP_FLAGS & ((1u << GPU_MATERIAL_POROSITY_SHIFT) - 1u);
    material.roughness = surface.surface.material.roughness;
    material.metallic = surface.surface.material.metallic;
    return material;
}

// Approved Gate 4 similarity: the same optional lobes, roughness and metallic each within 0.5. Under ray-traced
// bias correction this only selects neighbors; it never biases the estimate.
bool RAB_AreMaterialsSimilar(RAB_Material first, RAB_Material second)
{
    return first.lobeFlags == second.lobeFlags && abs(first.roughness - second.roughness) <= 0.5f &&
        abs(first.metallic - second.metallic) <= 0.5f;
}

RAB_Surface RAB_GetGBufferSurface(int2 pixelPosition, bool previousFrame)
{
    return RtxdiBridgeLoadSurface(pixelPosition, previousFrame);
}

bool RAB_IsSurfaceValid(RAB_Surface surface)
{
    return surface.valid;
}

float RAB_GetSurfaceLinearDepth(RAB_Surface surface)
{
    return surface.linearDepth;
}

float3 RAB_GetSurfaceNormal(RAB_Surface surface)
{
    return surface.surface.normal;
}

// RTXDI.2A: an out-of-view neighbor position is returned unchanged, so RAB_GetGBufferSurface reports it invalid and
// the SDK skips that neighbor before reading its reservoir: the first resampling pass checks the surface first, and the
// bias-correction pass revisits only neighbors the first pass accepted (both map positions through this function, so
// it must be deterministic). Clamping into the view instead sent every out-of-view disocclusion-boost neighbor of a
// pixel entering the view to the same border pixels, whose shared reservoirs then streaked inward with camera motion
// (build/rtxdi-2a/REPORT.md).
int2 RAB_ClampSamplePositionIntoView(int2 pixelPosition, bool previousFrame)
{
    return pixelPosition;
}

#endif
