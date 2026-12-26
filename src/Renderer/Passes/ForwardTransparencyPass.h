#pragma once

#include "Math/Matrix4.h"
#include "Renderer/Buffer.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/Pipeline.h"
#include "Renderer/Vertex.h"

#include <d3d12.h>

#include <cstddef>
#include <cstdint>

class DepthBuffer;
class DescriptorHeap;
class RenderTarget;
class ShaderLibrary;
class Texture;
class UploadBuffer;

// Forward transparency F1: ForwardTransparency.hlsl's ForwardTransparencyConstants flags.
namespace ForwardTransparencyFlags
{
    // One shadow ray toward the sun per fragment (the TLAS, the instance and material tables are bound).
    constexpr std::uint32_t SunShadow = 1u;
    // The table Lights through this frame's tile lists (set by Begin when it built them).
    constexpr std::uint32_t TileLists = 2u;
    // The fog in front of each fragment: the aerial perspective volume built this frame, and the haze volume
    // (EditorMistPass::GetTransparentHaze).
    constexpr std::uint32_t Aerial = 4u;
    constexpr std::uint32_t Haze = 8u;
    // The frame's environment (reflection cube, irradiance, BRDF table).
    constexpr std::uint32_t Environment = 16u;
    // F3 (design §7.1, §7.3). The SHARC radiance cache this frame (the sharc* fields; Begin clears it without the SHARC pipelines).
    constexpr std::uint32_t Sharc = 32u;
    // The front layer's mirror ray (smooth glass) and diffuse ray: need FrontDepth.
    constexpr std::uint32_t Mirror = 64u;
    constexpr std::uint32_t DiffuseRay = 128u;
    // Thick and frosted transmission read the scene color copy (sceneColorLevels / sceneColorIndices).
    constexpr std::uint32_t Refraction = 256u;
    // frontDepthIndex holds this recording's front-layer depth.
    constexpr std::uint32_t FrontDepth = 512u;
    // F4: mirror hits the tile lists cannot light (off screen, or behind the pixel's opaque depth) take the whole Light table
    // instead of the SHARC cache, whose frame-to-frame changes showed as speckle in glass reflections (the forward layer is composited
    // after Ray Reconstruction, so nothing denoises it). Off by default (about +1 ms on NeonCity); ENGINE_FORWARD_MIRROR_ALL_LIGHTS=1.
    constexpr std::uint32_t MirrorAllLights = 1024u;
    // Glass noise: cache reads take each entry's stable value (SharcCache stable buffer, sharcStableIndex), a running mean over
    // more frames than the resolved value, where it has one. Debug panel "Glass: stable cache read" (default on).
    constexpr std::uint32_t StableCache = 2048u;
    // Glass noise: the front layer's diffuse irradiance is a per-pixel running mean (the diffuse* history fields). Debug panel
    // "Glass diffuse: smoothed" (default on).
    constexpr std::uint32_t DiffuseSmoothed = 4096u;
    // Glass noise (20:14Z): the mirror ray's hit takes the cache's radiance (as the diffuse ray's does), not the table Lights plus a
    // bounce. Needs the cache (Sharc). Debug panel "Glass mirror: cache lighting" (default off: Josh 20:21Z, it adds noise).
    constexpr std::uint32_t MirrorCacheLighting = 8192u;
    // Glass noise (Josh 20:58Z, "direct-lit mirror"): the mirror hit is lit by its Lights and the sun plus an environment fill, with
    // no cache read (bounce or fallback: they were the mirror's noise, tower +0.57 vs +0.10, and about 2.3 ms). Set unless the
    // Debug panel's "Glass mirror: cache bounce (old)" is on.
    constexpr std::uint32_t MirrorDirect = 16384u;
    // Glass noise measurement (ENGINE_FORWARD_MIRROR_TERMS=nolist): the mirror hit without the table Lights.
    constexpr std::uint32_t MirrorNoLights = 32768u;
    // Glass noise measurement (ENGINE_FORWARD_OUTLIER=0): no outlier-aware input in the glass running means.
    constexpr std::uint32_t NoOutlier = 65536u;
    // Josh 21:58Z (compromise until path-traced transparency): every thick glass refracts, not only screenRefraction materials
    // (Debug "Glass refraction: all thick glass", default off).
    constexpr std::uint32_t ThickRefraction = 131072u;
    // Frosted glass traces the glass diffuse ray too (Debug "Glass diffuse ray: frosted glass", default off).
    constexpr std::uint32_t FrostedDiffuseRay = 262144u;
    // Glass cost (Josh 2026-12-06): the tile lists are ordered strongest first and mirror hits take only their first few Lights.
    constexpr std::uint32_t MirrorStrongLights = 524288u;
}

// Must match ForwardTransparency.hlsl ForwardTransparencyConstants. The caller fills the scene fields; Begin fills the tile
// list's fields (tileListIndex, tilesX, and the TileLists flag).
struct ForwardTransparencyConstants
{
    // The render camera's (jittered) inverse view projection: the tile lists' rays.
    Matrix4 inverseViewProjection;

    float cameraPosition[3]{};
    std::uint32_t flags = 0;

    float sunDirectionToLight[3]{};
    std::uint32_t tileListIndex = UINT32_MAX;

    float sunRadiance[3]{};
    std::uint32_t sceneLightBufferIndex = UINT32_MAX;

    std::uint32_t sceneLightCount = 0;
    std::uint32_t tilesX = 0;
    std::uint32_t depthIndex = UINT32_MAX;
    // GPU value per nit (Renderer::m_emissionRenderScale).
    float emissionScale = 0.0f;

    std::uint32_t environmentIndex = UINT32_MAX;
    std::uint32_t irradianceIndex = UINT32_MAX;
    std::uint32_t brdfLutIndex = UINT32_MAX;
    std::uint32_t aerialVolumeIndex = UINT32_MAX;

    std::uint32_t renderSize[2]{};
    std::uint32_t aerialSlices = 0;
    std::uint32_t aerialTiles = 0;

    // Kilometres.
    float aerialMaxDistance = 0.0f;
    std::uint32_t hazeIndex = UINT32_MAX;
    float hazeNear = 0.0f;
    float hazeLogPerSlice = 0.0f;

    std::uint32_t hazeSize[3]{};
    std::uint32_t topLevelValid = 0;

    // F2: the motion draw's opacity threshold (1 - mean transmittance).
    float motionThreshold = 0.5f;
    // F3: the front-layer depth (set by the renderer with FrontDepth), the mirror ray's roughness limit (full weight below half of
    // it) and the scene color's level count.
    std::uint32_t frontDepthIndex = UINT32_MAX;
    float mirrorRoughness = 0.1f;
    std::uint32_t sceneColorLevels = 0;

    // F3: the scene color's levels (0: the copy; each next half the size) and the roughness from which thin glass is frosted
    // (refracts a blurred copy). Josh 20:58Z ("hazy panes"): 0.2 (was 0.05), so clear panes with some haze (0.1-0.15, above the
    // mirror limit) blend over Ray Reconstruction's denoised background instead of taking a copy. The blur level still starts at
    // 0.05 (ForwardFrostedBlurStart in the shader), so frosted glass keeps its look.
    std::uint32_t sceneColorIndices[6] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
    float frostedRoughness = 0.2f;
    // F3: the frame's index (the diffuse ray's direction changes every frame, so Ray Reconstruction averages it).
    std::uint32_t frameIndex = 0;

    // F3: the SHARC radiance cache this frame (SharcCache::Constants' read fields).
    std::uint32_t sharcHashEntriesIndex = 0;
    std::uint32_t sharcAccumulationIndex = 0;
    std::uint32_t sharcResolvedIndex = 0;
    std::uint32_t sharcCapacity = 0;

    float sharcCameraPosition[3]{};
    float sharcSceneScale = 0.0f;

    float sharcRadianceScale = 0.0f;
    std::uint32_t sharcStableIndex = 0;
    // Glass diffuse smoothing's excess store (outlier-aware input): the previous frame's (SRV) and this frame's (UAV).
    std::uint32_t diffusePreviousExcessIndex = 0;
    std::uint32_t diffuseExcessUAV = 0;

    // Glass diffuse smoothing (DiffuseSmoothed): the previous frame's color and position histories (SRVs) and this frame's (UAVs).
    std::uint32_t diffusePreviousColorIndex = 0;
    std::uint32_t diffusePreviousPositionIndex = 0;
    std::uint32_t diffuseColorUAV = 0;
    std::uint32_t diffusePositionUAV = 0;

    // HazeVisibilityPass's volume (Aerial), UINT32_MAX: open air everywhere.
    std::uint32_t hazeVisibilityIndex = UINT32_MAX;
    // Decal phase P1 (former padding): the decal tables' frame element the Glass tier reads, UINT32_MAX without decals.
    std::uint32_t decalFrameIndex = UINT32_MAX;
    std::uint32_t hazeVisibilityPadding[2]{};
};

static_assert(sizeof(ForwardTransparencyConstants) == 64 + 16 * 16);

// F2: what a forward draw writes.
enum class ForwardDrawKind : std::uint32_t
{
    // PSForward: dual-source light and transmittance into the bound color (F1).
    Shade = 0,
    // PSForwardLayerOpacity: the RR transparency layer's opacity (target 0, opacity blend), front-layer motion (target 1, RG16F) and
    // the layer color's alpha coverage (target 2).
    LayerOpacity = 1,
    // PSForwardMotion: front-layer motion (one RG16F target) where the fragment hides most of what is behind it.
    Motion = 2,
    // F3, PSForwardFrontDepth: the nearest transparent depth (one R32F target, MIN blending).
    FrontDepth = 3,
    Count = 4
};

// Forward transparency F1 (build/transparency/Forward_Transparency_Design.md §5-§7): the pipelines that draw transparent
// materials into the fogged scene color with dual-source blending, and the screen-tile Light lists they read. The renderer
// collects, culls and sorts the draws and issues each one between BindDraw calls (its geometry binding is the renderer's).
//
// F2 adds the layer-opacity and motion pipelines (the same root signature) and BindTargets, which rebinds the outputs between the
// kinds of draw. Motion targets blend with alpha 1 (write) or 0 (keep), so the front-most fragment in draw order wins.
//
// F3 adds the front-depth pipelines (FrontDepth), PSForward's SHARC twin (ForwardTransparencySharc.hlsl, for Shade draws of a
// recording whose constants carry the Sharc flag) and the scene color chain's downsample (RecordColorLevels).
//
// Root parameters (every pipeline): 0 b0 the G-buffer's material root constants (11), 1 b1 camera, 2 b2 object, 3 b4 the
// pass constants, 4 t0 the TLAS, 5 b5 the draw's constants (2). Samplers: s0 the material sampler, s1 linear clamp.
class ForwardTransparencyPass
{
public:
    static constexpr std::uint32_t TileSize = 16;
    static constexpr std::uint32_t TileBytes = 1024;
    // F3: the scene color chain's levels (the copy and five halvings).
    static constexpr unsigned int SceneColorLevels = 6;
    // x: the nearest transparent's depth; y: the nearest refracting one's (glass order, 21:27Z).
    static constexpr DXGI_FORMAT FrontDepthFormat = DXGI_FORMAT_R32G32_FLOAT;

    // Pipelines per ForwardDrawKind: [0] back faces culled (one-sided, and the front faces of two-sided materials), [1] front faces
    // culled (the back faces two-sided materials draw first). Each has the mirrored-winding variant. colorFormat is the format of
    // every color and opacity target. sharc: also create PSForward's SHARC twin (NVIDIA's headers are deployed); without it the
    // Sharc flag is cleared and the rays' hits take the environment's irradiance.
    bool Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DXGI_FORMAT colorFormat, bool sharc);
    // H1 (load hitches): takes the pipelines of a pass initialized on a pipeline worker (Initialize with the same arguments and a
    // private shader library: pipelines only, no resources), leaving `prepared` empty. False, taking nothing, when `prepared` is
    // not initialized.
    bool AdoptPipelines(ForwardTransparencyPass& prepared);
    bool IsInitialized() const noexcept
    {
        for(const auto& pair : m_pipelines)
        {
            if(!pair[0].IsInitialized() || !pair[1].IsInitialized())
            {
                return false;
            }
        }

        return m_tilePipeline.GetRootSignature() != nullptr && m_downsamplePipeline.GetRootSignature() != nullptr &&
            m_refractionHistoryPipeline.GetRootSignature() != nullptr;
    }

    void Shutdown();
    // Size-dependent resources (the tile lists): released at a resize, while the GPU is idle; the next Begin creates them.
    void ReleaseResources();

    // Builds the tile lists (when the scene has table Lights), uploads the constants and binds `color` with `depth`
    // read-only. Returns false when nothing may be drawn this frame. tileCapacity: the largest extent (pixels) the lists are
    // created for on first use (the output extent, so that an After upscaling draw fits too); a Begin at a larger extent
    // walks the whole Light table instead.
    bool Begin(ID3D12GraphicsCommandList* commandList, ID3D12Device* device, DescriptorHeap& descriptorHeap, UploadBuffer& upload,
        RenderTarget& color, DepthBuffer& depth, ForwardTransparencyConstants constants,
        D3D12_GPU_VIRTUAL_ADDRESS cameraConstants, D3D12_GPU_VIRTUAL_ADDRESS topLevel, const std::uint32_t (&tileCapacity)[2]);

    // F3: builds levels 1..count-1 of the scene color chain from level 0 (each the 2 x 2 mean of the one above; UAVs) and leaves
    // every level readable by pixel shaders. Call with the frame's descriptor heap bound (the renderer calls it between light
    // draws, just before a refracting one, then rebinds the color).
    // Transparency perf: only the pixels of `region` (level-0 pixels [x0, y0, x1, y1), multiples of 2^(count - 1)) are built at
    // each level (scaled down); the rest keeps what it held.
    void RecordColorLevels(ID3D12GraphicsCommandList* commandList, Texture* levels, unsigned int count, const std::uint32_t region[4]) const;

    // Glass noise (option a): CSForwardRefractionHistory over a width x height extent with this recording's pass constants (b4) and
    // its root constants (b7, ForwardRefractionHistoryConstants), then a UAV barrier. The caller transitions the resources and
    // rebinds the color afterwards. The select mode (flag 2) builds a refraction copy's level 0 over its region with the same
    // kernel; the extent is then the region's size.
    static constexpr std::uint32_t RefractionHistoryConstantCount = 14;
    static constexpr std::uint32_t RefractionSelectFlag = 2u;
    void RecordRefractionHistory(ID3D12GraphicsCommandList* commandList, const std::uint32_t (&constants)[RefractionHistoryConstantCount],
        std::uint32_t width, std::uint32_t height) const;

    // F2: binds `count` targets (LayerOpacity: opacity, motion, layer color; Motion: motion; F3 FrontDepth: the front depth) with
    // `depth` read-only.
    static constexpr DXGI_FORMAT MotionFormat = DXGI_FORMAT_R16G16_FLOAT;
    void BindTargets(ID3D12GraphicsCommandList* commandList, RenderTarget* const* targets, unsigned int count, DepthBuffer& depth) const;

    // Binds the pipeline for one draw and the root arguments every draw shares; the caller sets the material root constants
    // (0) and the object constants (2), binds the geometry and draws.
    void BindDraw(ID3D12GraphicsCommandList* commandList, ForwardDrawKind kind, bool backFaces, bool mirrored, float thickness) const;

    // The tile lists' bytes (0 when none exist).
    std::uint64_t GetTileListBytes() const noexcept
    {
        return m_tileListBytes;
    }

private:
    Pipeline m_pipelines[static_cast<std::size_t>(ForwardDrawKind::Count)][2];
    // F3: Shade with the SHARC twin (bound instead of m_pipelines[Shade] while m_sharcRecording).
    Pipeline m_sharcShadePipelines[2];
    bool m_sharcRecording = false;
    ComputePipeline m_tilePipeline;
    ComputePipeline m_downsamplePipeline;
    ComputePipeline m_refractionHistoryPipeline;
    Buffer m_tileLists;
    std::uint64_t m_tileListBytes = 0;
    D3D12_GPU_VIRTUAL_ADDRESS m_cameraConstants = 0;
    D3D12_GPU_VIRTUAL_ADDRESS m_passConstants = 0;

public:
    // Matter MP0: this recording's pass constants (b4), for the particle sprites drawn among the light draws.
    D3D12_GPU_VIRTUAL_ADDRESS GetPassConstantsAddress() const noexcept
    {
        return m_passConstants;
    }

private:
    D3D12_GPU_VIRTUAL_ADDRESS m_topLevel = 0;
};
