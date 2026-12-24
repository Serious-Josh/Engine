#pragma once

#include "Passes/AODenoisePass.h"
#include "Passes/AreaLightShadowPass.h"
#include "Passes/DirectionalShadowMaps.h"
#include "Passes/LightTilesPass.h"
#include "Passes/LocalShadowAtlas.h"
#include "Passes/GIProbeVolume.h"
#include "Passes/AOResolvePass.h"
#include "Passes/AOTemporalPass.h"
#include "Passes/GISpatialDenoisePass.h"
#include "Passes/NrdDiffuseResolvePass.h"
#include "Passes/NrdPreparePass.h"
#include "Passes/NrdReflectionResolvePass.h"
#include "Passes/RayTracedAOPass.h"
#include "Passes/RayTracedGIPass.h"
#include "Passes/RayTracedReflectionPass.h"
#include "Passes/RayTracedShadowPass.h"
#include "Passes/ReflectionContributionLimitPass.h"
#include "Passes/ShadowDenoisePass.h"

#include "ModeResourceResidency.h"

class DescriptorHeap;
class GraphicsDevice;

// M0c.1: the passes only the Legacy lighting mode records, owned together. No path-traced mode (Path Tracing or
// Reference) and no shared stage reads them; their only other uses are Initialize, ResetSceneHistory and Shutdown.
// Includes Legacy's NRD preparation and resolve textures (attributed to Denoisers / Upscaling by their own passes).
//
// Not included, deliberately:
// - The Legacy REBLUR instance (m_nrdReflectionDenoiser): owned by NRD retention, and its
//   recreation can wait for the GPU, which must not move into a recording.
//
// The passes follow the render extent only while Legacy renders. They are created at startup in Renderer's existing
// order. M0c.2: while Legacy is inactive their textures may retire (Renderer::UpdateLegacyLightingRetention); pipelines
// stay, and the next Legacy frame recreates the textures through Resize. Shutdown is unchanged.
struct LegacyLightingResources
{
    // M0c.2 residency of the passes' textures and descriptors (the policy Path Tracing also uses; Renderer owns it).
    using Retention = ModeResourceResidency;

    Retention retention;

    RayTracedShadowPass rayTracedShadowPass;
    RayTracedReflectionPass rayTracedReflectionPass;
    RayTracedGIPass rayTracedGIPass;
    RayTracedAOPass rayTracedAOPass;
    AOTemporalPass aoTemporalPass;
    AODenoisePass aoDenoisePass;
    AOResolvePass aoResolvePass;
    ReflectionContributionLimitPass reflectionContributionLimitPass;
    GISpatialDenoisePass giSpatialDenoisePass;
    ShadowDenoisePass shadowDenoisePass;
    NrdPreparePass nrdReflectionPreparePass;
    NrdPreparePass nrdGIPreparePass;
    NrdReflectionResolvePass nrdReflectionResolvePass;
    NrdDiffuseResolvePass nrdDiffuseResolvePass;
    // Ray Tracing mode L2 (R-30): the sun's cascaded shadow maps. Not render-extent sized: created on the first frame that
    // uses them (EnsureMaps) and released with the textures below; the caster pipelines follow the scene's vertex layout.
    DirectionalShadowMaps sunShadowMaps;
    // L2b: the composite's screen-tile light grid (lists sized to the render extent on first use).
    LightTilesPass lightTilesPass;
    // L2c: point and spot Light shadows (created on first use, released with the textures below).
    LocalShadowAtlas localShadowAtlas;
    // L3b: the GI's probe volume (created on first use, released with the textures below; its pipelines stay).
    GIProbeVolume probeVolume;
    // Area lights (A3): the Area Light shadow ratios (created on the first frame with Area Lights, released with the textures
    // below and on every resize; its pipelines stay).
    AreaLightShadowPass areaLightShadowPass;

    // Records the render extent every pass was initialized or last resized for.
    void MarkSized(unsigned int width, unsigned int height) noexcept
    {
        m_width = width;
        m_height = height;
    }

    // False after a scene resize skipped the passes (stale) or after a failed resize.
    bool IsSizedFor(unsigned int width, unsigned int height) const noexcept
    {
        return m_width == width && m_height == height;
    }

    // Resizes every pass to the render extent (GI, AO and the GI preparation at half extent), in the order the scene
    // resize used. The caller guarantees that no submitted or recorded GPU work still references the passes' resources
    // or descriptors. A failure leaves the set unsized.
    bool Resize(GraphicsDevice& graphicsDevice, DescriptorHeap& descriptorHeap, unsigned int width, unsigned int height);

    // M0c.2: releases every pass's render-extent textures and their descriptors (pipelines stay) and leaves the set
    // unsized. Descriptor indices return to the heap immediately, so the caller guarantees that the GPU has completed every
    // submission that used them and that nothing recorded since references them.
    void ReleaseTextures();

private:
    unsigned int m_width = 0;
    unsigned int m_height = 0;
};
