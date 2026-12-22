#pragma once

#include "Renderer/Buffer.h"
#include "Renderer/ComputePipeline.h"
#include "Renderer/RayTracing/TopLevelAccelerationStructure.h"

#include <wrl/client.h>
#include <d3d12.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

class DescriptorHeap;
class ShaderLibrary;
class UploadBuffer;

// M5.1 ReSTIR PT Enhanced (configuration B, Editor-only, experimental): what a frame of the unified initial path sampling
// does. The defaults are the published configuration (Documentation/Rendering/ReSTIR_PT_Enhanced_M5_Implementation_
// Specification.md); the other values exist for the M5.1 correctness gates and are never selected by a project.
struct ReSTIRPTSettings
{
    // Plain ReSTIR PT's reuse (reservoirs, temporal and spatial reuse, their history and diagnostics) was retired on
    // 2026-12-02 (Josh): Path Tracing is the hybrid, whose bounce kernel sums every path tree (Documentation/Handoff/
    // ReSTIR_PT_Retirement_Plan.md).
    // The SHARC radiance cache at x3 (Documentation/Rendering/SHARC_ReSTIR_PT_Investigation.md): every path ends at x3 with
    // NVIDIA SHARC's multi-bounce radiance where SHARC admits x3 (no further light where it refuses), except mirror chains
    // seen from the camera; cache endings are not reused. Off: conventional depth-limited paths. Needs NVIDIA SHARC
    // (SharcCache::CapabilityFailure) and a path depth of at least 3; the Editor's switch resets ReSTIR PT's history.
    bool sharc = true;
    // M5.1-2: RIS over light-tile candidates (32 at the primary hit, 32 / j^2 at bounce j); off: one candidate.
    bool ris = true;
    // Gate isolation: direct (k <= 2) or indirect (k >= 3) candidates only.
    bool directOnly = false;
    bool indirectOnly = false;
    std::uint32_t primaryCandidates = 32;
    std::uint32_t tileCount = 128;
    std::uint32_t tileSize = 1024;
    // The paper vertex index from which Russian roulette follows a continuation. 0 follows the frame's production setting
    // (russianRouletteDepth, the same path space as configuration A); NeverRoulette disables it.
    static constexpr std::uint32_t NeverRoulette = 0xFFFFFFFFu;
    std::uint32_t rouletteFromVertex = 0;
    // Records the GPU counters (rays, candidates, selected lengths, would-clamp contributions).
    bool counters = false;
    // M5.1 T-1.8 test only (unpackaged diagnostics): NaN injected at the pixels with x % 61 == 7 and y % 53 == 5, into their
    // x1 table-light NEE candidate (the stream must drop it) or into each sample's result (the sample must be rejected).
    enum class Inject : std::uint32_t
    {
        None,
        CandidateNaN,
        ResultNaN
    };
    Inject inject = Inject::None;
    // M5.4 C4: the published reconnection criteria (Eq. 5 dual ray footprint, c = 0.02, + single-vertex roughness
    // alpha_min = 0.2) in place of the original ones (d_min, both vertices rough). neeInverseProxy (test only, A'): NEE
    // leaving x_k takes the inverse footprint with the BSDF density toward the light (the default, Option B, skips it).
    bool footprintCriteria = true;
    bool neeInverseProxy = false;
    // P-03 glass reflection smear: x1 takes path-traced glass's reflection at least a quarter of the time
    // (RESTIR_PT_FLAG_GLASS_REFLECTION_FLOOR).
    bool glassReflectionFloor = false;
    // M5.6 O0 (ENGINE_RESTIR_PT_REGIR=0 or the Editor's "ReGIR light candidates" turns it off; ENGINE_REGIR=0 disables
    // ReGIR for both estimators): above ReGIRSettings::localLightThreshold local lights, the table-light NEE candidates
    // come from the shared ReGIR cells (Renderer::PrepareReGIRFrame) instead of the global light tiles. Proposal only:
    // the candidate's integrand keeps p_1 = the light's global realized probability (RestirPtTableLightNee), so history,
    // shifts and MIS are unchanged and the switch is not part of the history signature.
    bool regir = true;
    // M5.6 O0.1: ReSTIR PT's own ReGIR window, in cells per axis (ReSTIR DI keeps ReGIRSettings::windowCells; one shared
    // slot buffer is sized for either). 16 (64 m across at 4 m cells) was the O0 default; 32 (128 m) is the default since
    // the user decision of 2026-11-23. ENGINE_RESTIR_PT_REGIR_WINDOW or the Editor's "ReGIR grid" (16 or 32). Proposal
    // only: not in the history signature.
    std::uint32_t regirWindow = 32;
    // M5.6 O0.2 (user-approved defaults 2026-11-23: both on wherever ReGIR is active; ReSTIR PT builds only, ReSTIR DI's
    // slots are unchanged; ENGINE_RESTIR_PT_REGIR_CONE=0 / _DIRECT=0 or the Editor turn either off):
    //   regirCone: the ReGIR cell target includes an upper bound of a spot light's cone factor over the cell's lookup region
    //     (ENGINE_RESTIR_PT_REGIR_CONE=1, Editor "ReGIR spot-cone bound"). Changes the proposal only;
    //   regirDirectFetch: slots hold scene-table indices, so a candidate needs no index map, and p_1 is read once for the
    //     selected light (ENGINE_RESTIR_PT_REGIR_DIRECT=1, Editor "ReGIR direct fetch"). Same distribution as the map path.
    bool regirCone = true;
    bool regirDirectFetch = true;
    // M5.6 flashing fix (user-approved 2026-11-23): ReSTIR PT's ReGIR slots per cell (ReSTIR DI keeps
    // ReGIRSettings::lightsPerCell, 64). Every pixel of a cell draws from the same per-frame slots, so with 64 slots a
    // cell's estimate brightens or darkens coherently frame to frame and RR shows it as flashing; 256 removed the still-
    // camera flashing (ManyLight_1024: 3% -> 0.07% of tiles) for about +1 ms at a 32-cell window. Proposal only (each slot
    // keeps its unbiased W). Default 512 (user choice after visual testing: no flashing still or moving);
    // ENGINE_RESTIR_PT_REGIR_SLOTS or the Editor's "ReGIR slots per
    // cell" slider (up to Renderer::ReGIRMaximumSlotsPerCell, the buffer's capacity). Measured (32-cell window): 64 -> 256
    // -> 1024 slots: still flashing 3% -> 0.07% -> 0%, grid build 0.26 -> 1.0 -> 4.3 ms.
    std::uint32_t regirSlots = 512;
    // Point-light noise fix #1 (user-approved 2026-11-23): ReSTIR PT's ReGIR slots are drawn exactly in proportion to the
    // cell target over the cell's padded list and small wide pool, with W = 1 / q, instead of by 4-candidate RIS, whose
    // W only estimates 1 / q (ReGIRPresample.hlsl mainExact; cells outside the M4.1 grid or with a large wide pool keep the
    // RIS draw). Changes the proposal: q is the cell target itself. ENGINE_RESTIR_PT_REGIR_PROPOSAL=ris or the Editor's
    // "ReGIR exact slot proposal" restores the RIS draw.
    bool regirExactProposal = true;
    // Point-light noise fix #2 (user-approved 2026-11-23): a spot light's cone factor in the ReGIR cell target is its mean
    // over a 3 x 3 x 3 grid of the cell's lookup region (at least 0.05 of the conservative bound, so coverage is unchanged)
    // instead of the bound alone, which let spots crowd point lights out of the slots where their cones barely reach.
    // Proposal only. ENGINE_RESTIR_PT_REGIR_SPOT_TARGET=bound or the Editor's "ReGIR representative spot target" restores
    // the bound (with regirCone).
    bool regirSpotTarget = true;
    // The adaptive light sampler (on by default, user decision 2026-11-23): ReSTIR PT's ReGIR kernel draws its candidates
    // from per-receiver proposals over the light grid's lists (the adaptive walk at x1, uniform members deeper) instead of
    // the ReGIR slots. The Editor's "Adaptive x1 light sampling" or ENGINE_RESTIR_PT_LIST_START=off switches it off at run
    // time; ENGINE_RESTIR_PT_LIST_PROTOTYPE=0 compiles it out (then this is ignored).
    bool regirListPrototype = true;
    // Window noise (2026-12-08): light sampling takes emissive mesh lights at a surface seen through clear glass or in a mirror
    // (RESTIR_PT_CHAIN_MESH_LIGHTS). ENGINE_PT_GLASS_MESH_LIGHTS=0 turns it off.
    bool chainMeshLights = true;
    // Path regularization: the least specular roughness behind a non-delta bounce, 0 off (ENGINE_PT_PATH_REGULARIZATION;
    // off by default: no measurable change on NeonCity).
    float roughnessFloor = 0.0f;
    // The largest luminance of one indirect contribution, in render units at reference EV100 10, 0 no limit
    // (ENGINE_PT_INDIRECT_LIMIT).
    float indirectLimit = 0.0f;
};

// The local lighting discontinuity regions one frame can carry (RESTIR_PT_MAX_DISCONTINUITY_REGIONS in the shader).
inline constexpr std::uint32_t ReSTIRPTMaxDiscontinuityRegions = 16;

// GPU layout of RestirPtConstants (register b2, assets/Shaders/ReSTIRPT/RestirPtInitialBody.hlsli).
struct ReSTIRPTConstants
{
    std::uint32_t reservoirIndex = 0xFFFFFFFFu;
    std::uint32_t lightTileIndex = 0xFFFFFFFFu;
    std::uint32_t lightSamplingIndex = 0xFFFFFFFFu;
    std::uint32_t flags = 0;

    std::uint32_t tileCount = 0;
    std::uint32_t tileSize = 0;
    std::uint32_t primaryCandidates = 0;
    std::uint32_t rouletteFromVertex = 0;

    std::uint32_t frameIndex = 0;
    std::uint32_t counterIndex = 0xFFFFFFFFu;
    // Wavefront (ENGINE_PTS_WAVEFRONT): the records, arguments and queues of the paths K2 defers to x2 trace and x3 shade
    // (raw UAV; 0xFFFFFFFF: K2 traces its own rays).
    std::uint32_t bounceTailIndex = 0xFFFFFFFFu;
    std::uint32_t tableLightCount = 0;

    // M5.1-4: the original reconnection criteria's minimum distance (2% of the smallest scene dimension), the roughness
    // threshold alpha_min, and the count of per-instance transforms bound at t1 (RestirPtInstanceTransform).
    float reconnectionMinDistance = 0.0f;
    float reconnectionRoughness = 0.2f;
    std::uint32_t transformCount = 0;
    // M5.5 Stage 1: the history scene's TLAS descriptor (0xFFFFFFFF without one).
    std::uint32_t historySceneIndex = 0xFFFFFFFFu;

    // M5.2 temporal reuse: the previous frame's reservoirs (raw UAV, 0xFFFFFFFF without history), whether history may be
    // read, the G-buffer motion texture (current UV - previous UV, view-depth change), and the temporal confidence cap.
    std::uint32_t previousReservoirIndex = 0xFFFFFFFFu;
    std::uint32_t historyValid = 0;
    std::uint32_t motionIndex = 0xFFFFFFFFu;
    std::uint32_t temporalConfidenceCap = 20;

    // The previous frame's G-buffer (PreviousGBufferView), valid only with historyValid.
    std::uint32_t previousDepthIndex = 0;
    std::uint32_t previousSurfaceIndex = 0;
    std::uint32_t previousGeometricNormalIndex = 0;
    std::uint32_t previousMaterialIndex = 0;

    // The previous camera (position, forward) and the current camera's forward: linear depth is dot(forward, p - camera).
    float previousCameraPosition[3]{};
    // M5.4 C5: the replay list (count, then packed pixels) and which temporal-pass dispatch (0 all pixels, 1 the list).
    std::uint32_t replayListIndex = 0xFFFFFFFFu;
    float previousCameraForward[3]{};
    std::uint32_t replayPass = 0;
    float cameraForward[3]{};
    // Optimization experiment B1a: the stagnancy maps (written this frame, read from the previous frame).
    std::uint32_t stagnancyOutputIndex = 0xFFFFFFFFu;

    // The previous camera-relative inverse view-projection (row-major, as PreviousGBufferCamera holds it).
    float previousInverseCameraRelativeViewProjection[16]{};

    // M5.3 spatial reuse (0xFFFFFFFF while it is off): the initial/temporal kernel's reservoirs, the final reservoirs,
    // the pair records, the pairing textures, and this frame's pairing transforms (uint4 per texture: size | flags << 16,
    // offset x, offset y, first texel).
    std::uint32_t spatialScratchIndex = 0xFFFFFFFFu;
    std::uint32_t spatialOutputIndex = 0xFFFFFFFFu;
    std::uint32_t pairsIndex = 0xFFFFFFFFu;
    std::uint32_t pairingIndex = 0xFFFFFFFFu;
    std::uint32_t pairingTransform[12]{};
    // M5.4 C6 dual motion vectors: the current camera-relative view-projection (row-major), the G-buffer raster identity,
    // and ReSTIR PT's instance history (last frame's, read; this frame's, written).
    float cameraRelativeViewProjection[16]{};
    std::uint32_t identityIndex = 0xFFFFFFFFu;
    std::uint32_t previousInstanceIndex = 0xFFFFFFFFu;
    std::uint32_t instanceOutputIndex = 0xFFFFFFFFu;
    // M5.5-B: the final-shading decorrelation probability (ReSTIRPTSettings::decorrelation).
    float decorrelation = 0.0f;
    // M5.4 C7: this frame's duplication map (written) and last frame's (read by temporal reuse).
    std::uint32_t duplicationOutputIndex = 0xFFFFFFFFu;
    std::uint32_t previousDuplicationIndex = 0xFFFFFFFFu;
    // Optimization experiment A5: spatial partners used (ReSTIRPTSettings::spatialPairs).
    std::uint32_t spatialPairCount = 3;
    std::uint32_t stagnancyPreviousIndex = 0xFFFFFFFFu;

    // M5.6 O0: this frame's ReGIR slots (raw UAV: 64-byte header, then uint2(RTXDI local index, W) per slot; 0xFFFFFFFF:
    // the light tiles) and, per RTXDI local light, uint2(table index, asuint(global realized probability)) (raw SRV).
    std::uint32_t regirSlotsIndex = 0xFFFFFFFFu;
    std::uint32_t regirLightsIndex = 0xFFFFFFFFu;
    // 0: the adaptive light sampler's mode bits; 1: the bounce split's dispatch arguments (raw UAV).
    std::uint32_t regirPadding[2]{};

    // M5.6 B4 cost attribution (diagnostic only, biased; ENGINE_RESTIR_PT_DIAG_SKIP_DISTANT): bit 0 skips the sun's NEE
    // stream, bit 1 the environment's. 0 in every rendering mode.
    std::uint32_t diagnosticFlags = 0;
    // Window noise: ReSTIRPTSettings::roughnessFloor, and indirectLimit in the frame's render units.
    float roughnessFloor = 0.0f;
    float indirectLimit = 0.0f;
    // T4-D1: the bounce split's material sort, ReSTIRPTBounceSortPlain | ReSTIRPTBounceSortFull (0: K2 reads K1's order).
    std::uint32_t bounceSort = 0;

    // History through lighting changes: local lighting discontinuities since the committed frame (world-space spheres,
    // centre xyz and radius w; FrameLighting.h DetectLightingDiscontinuities). Temporal reuse is refused at surfaces inside
    // them this frame (RestirPtFindTemporalNeighbor); more regions than fit become a global drop.
    std::uint32_t discontinuityCount = 0;
    // ECS phase 9 (9b-2): words of the geometry-change bits (t3, one bit per render slot whose ray-traced geometry changed
    // since the history frame); 0: none this frame. Temporal reuse is refused for a pair reconnecting at such a slot.
    std::uint32_t geometryChangedWords = 0;
    // The bounce split: K2's pixel list, and the frame's sample a dispatch traces.
    std::uint32_t bounceListIndex = 0xFFFFFFFFu;
    std::uint32_t bounceSample = 0;
    float discontinuityRegions[ReSTIRPTMaxDiscontinuityRegions][4]{};

    // The SHARC radiance cache at x3 (read only by kernels compiled with RESTIR_PT_SHARC): this frame's NVIDIA SHARC buffers
    // (raw UAV descriptors; sharcCapacity 0: no cache this frame, and paths run as without SHARC), the hash grid's camera
    // and scale.
    std::uint32_t sharcHashEntriesIndex = 0xFFFFFFFFu;
    std::uint32_t sharcAccumulationIndex = 0xFFFFFFFFu;
    std::uint32_t sharcResolvedIndex = 0xFFFFFFFFu;
    std::uint32_t sharcCapacity = 0;
    float sharcCameraPosition[3]{};
    float sharcSceneScale = 0.0f;
    float sharcRadianceScale = 0.0f;
    std::uint32_t sharcFlags = 0;
    std::uint32_t sharcPadding[2]{};
};

// M5.1-4 (M5.2 prerequisite): one render object's transforms, indexed by TLAS InstanceID (the render-object index, as PSR's
// transforms): the first three rows of its model matrix (world = M p) and of the inverse. Rebuilds a reconnection vertex
// from its stored instance, primitive and barycentrics without tracing (RestirPtRebuildVertex).
struct ReSTIRPTInstanceTransform
{
    float objectToWorld[12]{};
    float worldToObject[12]{};
    // M5.4 C6: previous-frame world space to this frame's for this instance's points (the identity when unmoved).
    float previousToCurrent[12]{};
    // M5.5 Stage 1: the previous frame's model matrix and its inverse (rows 0-2), for the history scene.
    float previousObjectToWorld[12]{};
    float previousWorldToObject[12]{};
};

// 448 bytes before the lighting discontinuity regions (16 + 16 x 16 bytes, ahead of the SHARC fields).
static_assert(sizeof(ReSTIRPTConstants) == 448 + 16 + ReSTIRPTMaxDiscontinuityRegions * 16,
    "ReSTIRPTConstants must match RestirPtConstants (b2).");
static_assert(offsetof(ReSTIRPTConstants, discontinuityRegions) % 16 == 0 &&
    offsetof(ReSTIRPTConstants, sharcHashEntriesIndex) % 16 == 0,
    "ReSTIRPTConstants: the discontinuity regions and the SHARC fields start HLSL registers.");

// GPU layout of RestirPtLightTileConstants (register b0, assets/Shaders/ReSTIRPT/RestirPtLightTiles.hlsl).
struct ReSTIRPTLightTileConstants
{
    std::uint32_t lightSamplingIndex = 0;
    std::uint32_t outputIndex = 0;
    std::uint32_t tileCount = 0;
    std::uint32_t tileSize = 0;

    std::uint32_t frameSeed = 0;
    std::uint32_t tableLightCount = 0;
    std::uint32_t padding[2] = {};
};

static_assert(sizeof(ReSTIRPTLightTileConstants) == 32, "ReSTIRPTLightTileConstants must match its HLSL layout.");

// Cooked-game port (2026-11-26): where ReSTIR PT's pipeline preparation reads its shaders. The Editor compiles from the loose
// shader root; a packaged game loads the cooked bootstrap (the renderer's shared copy, as the PSR auxiliary worker reads it).
// Exactly one is set.
struct ReSTIRPTShaderSource
{
    std::filesystem::path shaderRoot;
    std::shared_ptr<const std::vector<std::byte>> packagedShaders;
};

// The material tiers of ReSTIR PT's production kernels, one bit per feature compiled in (ShaderVariantTable.inl): the
// OpenPBR layered lobes (coat, fuzz, thin film, anisotropy) and, POM B2, the relief's own shadow at parallax occlusion
// mapping pixels. The base tier compiles both out; each other tier is a pipeline set of its own, prepared only once a
// published material needs it. The value is also the tier's index.
enum class ReSTIRPTMaterialTier : std::uint32_t
{
    Base = 0,
    Layered = 1,
    Relief = 2,
    LayeredRelief = 3
};

constexpr std::size_t ReSTIRPTMaterialTierCount = 4;

// The tier a material table needs.
constexpr ReSTIRPTMaterialTier ReSTIRPTMaterialTierFor(bool layeredLobes, bool parallax)
{
    return static_cast<ReSTIRPTMaterialTier>((layeredLobes ? 1u : 0u) | (parallax ? 2u : 0u));
}

// The suffix the variant table gives the tier's kernels ("Layered", "Relief", "LayeredRelief"; empty for the base
// tier), and a description for the log.
const char* ReSTIRPTMaterialTierSuffix(ReSTIRPTMaterialTier tier);
const char* ReSTIRPTMaterialTierDescription(ReSTIRPTMaterialTier tier);

// ReSTIR PT's compute pipelines and its pairing textures' texels, prepared apart from the pass (ReSTIRPTPass::
// PreparePipelines), so activating ReSTIR PT creates no pipeline on the render thread: the GPU driver takes 0.1-0.5 s per
// kernel with a warm shader cache and seconds per kernel after a shader change. Holds only immutable device objects and CPU
// data that no GPU work has used. ReSTIRPTPass::Initialize adopts the pipelines (adding references); Shutdown releases this
// set's own references.
// Startup work (4.2): the test-only and off-by-default kernels, in groups a development switch needs together. The
// Editor prepares the production kernels at startup (with the groups the saved settings already use) and a group on first
// use; a packaged game never cooks or prepares any group.
enum ReSTIRPTKernelGroup : std::uint32_t
{
    // No group is left: the diagnostics, visibility bench, temporal reuse and duplication map kernels were retired with
    // plain ReSTIR PT on 2026-12-02 (the group machinery stays for future test-only kernels).
    ReSTIRPTKernelGroupAll = 0u,
};

// T4-D1: which of the bounce split's K2 lists are sorted by hit material (RestirPtConstants::bounceSort,
// RESTIR_PT_BOUNCE_SORT_* in RestirPtBounceSortLayout.hlsli).
constexpr std::uint32_t ReSTIRPTBounceSortPlain = 1u;
constexpr std::uint32_t ReSTIRPTBounceSortFull = 2u;

struct ReSTIRPTPreparedPipelines
{
    // The bounce kernels (R-41): K1 (x1) and K2 (x2 onward, without and with ReGIR) for hits with translucency, a specular map or
    // vertex colors (bounceSecond) and without (bouncePlain).
    ComputePipeline bounceFirst;
    ComputePipeline bounceSecond;
    ComputePipeline bounceSecondReGIR;
    ComputePipeline bouncePlain;
    ComputePipeline bouncePlainReGIR;
    // Another material tier's, filled only in that tier's own set (`tier` below); the members above are the base tier. A layered
    // tier has only K1: K2 has no layered lobes.
    ComputePipeline bounceFirstTier;
    ComputePipeline bounceSecondTier;
    ComputePipeline bounceSecondReGIRTier;
    ComputePipeline bouncePlainTier;
    ComputePipeline bouncePlainReGIRTier;
    // Wavefront W1: x3 shade (RestirPtBounceThirdCS) for each K2 above (the same shader), SHARC sets only
    // (ENGINE_PTS_WAVEFRONT=0: none).
    ComputePipeline bounceThird;
    ComputePipeline bounceThirdReGIR;
    ComputePipeline bounceThirdPlain;
    ComputePipeline bounceThirdPlainReGIR;
    ComputePipeline bounceThirdTier;
    ComputePipeline bounceThirdReGIRTier;
    ComputePipeline bounceThirdPlainTier;
    ComputePipeline bounceThirdPlainReGIRTier;
    // Wavefront W1: x2 trace, the deferred paths' rays (K3 above is x3 shade), alike.
    ComputePipeline bounceTrace;
    ComputePipeline bounceTraceReGIR;
    ComputePipeline bounceTracePlain;
    ComputePipeline bounceTracePlainReGIR;
    ComputePipeline bounceTraceTier;
    ComputePipeline bounceTraceReGIRTier;
    ComputePipeline bounceTracePlainTier;
    ComputePipeline bounceTracePlainReGIRTier;
    ComputePipeline lightTiles;
    ComputePipeline regirLights;
    ComputePipeline meshLightCdf;
    // T4-D1: the bounce split's material sort (RestirPtBounceSort.hlsl), base set only (no tier or SHARC twin).
    ComputePipeline bounceSortScan;
    ComputePipeline bounceSortScatter;
    // Whether the kernels are the SHARC twins (ShaderVariantTable.inl, the SHARC radiance cache at x3 compiled in), set by
    // the caller before preparing from NVIDIA SHARC's capability; a set prepared for the other choice is not adopted.
    bool sharc = false;
    // Set by the caller: Base for the pass's own set; another tier for that tier's set (only its *Tier members, no
    // pairing textures), prepared once a published material needs it and adopted by ReSTIRPTPass::AdoptTierPipelines.
    ReSTIRPTMaterialTier tier = ReSTIRPTMaterialTier::Base;
    // Startup work (4.2), set by the caller: whether the set holds its tier's production kernels (false for a set that only
    // adds kernel groups to an adopted one), and which ReSTIRPTKernelGroup bits it adds. Packaged sources ignore the groups.
    bool production = true;
    std::uint32_t groups = ReSTIRPTKernelGroupAll;
    // The first failure (a shader that did not compile, a pipeline that could not be created, a failed pairing check).
    std::string failure;

    void Shutdown();
};

// M5.1: configuration B's resources and pipelines. The initial-sampling pipeline has the path tracer's root signature plus
// RestirPtConstants at b2; PathTraceReferencePass::ExecuteReSTIRPT binds its targets and dispatches it, so the
// accumulation, output, statistics and extraction textures are the path tracer's own (NRD, RR and tone mapping read them
// unchanged). This pass owns:
//   the light tiles (tileCount * tileSize entries of 8 bytes, rebuilt every frame; raw UAV + SRV);
//   the reservoirs (ReservoirBytes per render pixel, two sets for temporal reuse (M5.2): one written per frame, the other
//     the committed previous frame's; raw UAV; render-extent sized);
//   the counters (CounterCount 32-bit words, raw UAV; written only when ReSTIRPTSettings::counters).
// Created on first use (Initialize, then EnsureReservoirs at the extent), released by ReleaseTextures (extent resources) and
// Shutdown. Lifetime follows the WaitForGPU model: the caller guarantees the GPU no longer uses what it releases.
// History follows RtxdiResources (R4): BeginFrame prepares a pending frame from the committed state; only CommitFrame,
// called after the command list was submitted, makes it the previous frame. A recording that fails or is never submitted
// is abandoned and changes nothing; InvalidateHistory drops both.
class ReSTIRPTPass
{
    public:
    // 64 counters, then the T-2.1 round 3 diagnostics (test only, self-shift runs): histograms, energy sums and dumps (see
    // RESTIR_PT_COUNTER_GEOMETRY .. RESTIR_PT_COUNTER_DUMPS in RestirPtInitialBody.hlsli). M5.6 Stage 0: 80 words from 14208,
    // the zero-contribution classification (RESTIR_PT_COUNTER_ZERO); M5.6 O0 investigation: 64 words from 14288
    // (RESTIR_PT_COUNTER_ZERO2); M5.6 B5: 32 words from 14352 (RESTIR_PT_COUNTER_SHIFTS). Then the last 32 words: the layered
    // split (RESTIR_PT_COUNTER_LAYERED, 8 words) and the distant roulette (RESTIR_PT_COUNTER_ROULETTE, 24 words). R-15: the
    // retired point-light noise log (128 x 68 records of 20 words) no longer pads the buffer.
    static constexpr std::uint32_t CounterCount = 14384 + 32;
    static constexpr std::uint64_t LightTileEntryBytes = 8;

    ReSTIRPTPass() = default;
    ReSTIRPTPass(const ReSTIRPTPass&) = delete;
    ReSTIRPTPass& operator=(const ReSTIRPTPass&) = delete;

    // Compiles and creates every pipeline into prepared and builds the pairing texels: the pipelines in parallel on a few
    // threads of their own, each with a private ShaderLibrary rooted at the source's shader root (DXC and the driver compile
    // one shader per call on the calling thread), or, packaged, sharing one library over the cooked bootstrap (loading is a
    // lookup there; only the driver's compile runs in parallel). A packaged set holds the production pipelines only: the
    // test-only and off-by-default kernels are never cooked, and nothing selects them without their development switches.
    // Touches no pass state and calls only free-threaded device methods, so it may run on any thread; it returns when
    // everything is created. False, with prepared.failure, when anything failed.
    static bool PreparePipelines(ID3D12Device* device, const ReSTIRPTShaderSource& source,
        ReSTIRPTPreparedPipelines& prepared);
    // Prepares the pipelines here, blocking (PreparePipelines with this SHARC choice), then initializes from them as below.
    // For callers without prepared pipelines.
    bool Initialize(ID3D12Device* device, const ReSTIRPTShaderSource& source, bool sharc, DescriptorHeap& descriptorHeap,
        ResourceUploader& uploader, const ReSTIRPTSettings& settings);
    // Adopts the prepared pipelines and pairing texels (a failed set fails the pass with its failure) and creates the
    // extent-independent buffers (sized for settings' tiles). Render thread. A failure is sticky and reported by
    // GetFailure. The caller still releases prepared (Shutdown).
    bool Initialize(ID3D12Device* device, DescriptorHeap& descriptorHeap, ResourceUploader& uploader,
        const ReSTIRPTSettings& settings, ReSTIRPTPreparedPipelines& prepared);
    // The bounce split (R-41): K1 samples x1's lobe and traces its ray, K2 continues at x2 over the pixels whose ray hit,
    // dispatched indirectly.
    // K2's pixel list (two counts, 4 B per pixel, then T4-D1's sort keys, key counts and offsets and sorted list;
    // RestirPtBounceSortLayout.hlsli), dispatch arguments (three records: the classes' K2s and the sort scatter) and command
    // signature, created on first use.
    bool EnsureBounceSplit(ID3D12Device* device, DescriptorHeap& descriptorHeap);

    // T4-D1: the sort's kernels (RestirPtBounceSort.hlsl).
    const ComputePipeline& GetBounceSortScanPipeline() const
    {
        return m_bounceSortScanPipeline;
    }

    const ComputePipeline& GetBounceSortScatterPipeline() const
    {
        return m_bounceSortScatterPipeline;
    }

    // T4-D1: true once after the bounce list is created, whose key counts must be cleared before K1 first counts into them
    // (the scan clears them after that). The caller records the clear when it takes this.
    bool TakeBounceSortClear()
    {
        const bool pending = m_bounceSortClearPending;
        m_bounceSortClearPending = false;
        return pending;
    }

    Buffer& GetBounceList()
    {
        return m_bounceList;
    }

    Buffer& GetBounceArguments()
    {
        return m_bounceArguments;
    }

    ID3D12CommandSignature* GetBounceSignature() const
    {
        return m_bounceSignature.Get();
    }

    // K1 of the active tier.
    const ComputePipeline& GetBounceFirstPipeline() const
    {
        const TierPipelines* tier = ActiveTierPipelines();
        return tier ? tier->bounceFirst : m_bounceFirstPipeline;
    }

    // K2 for a class of hits (plain: the materials without translucency, a specular map or vertex colors), of the active tier
    // without its layered lobes (later bounces use base lobes): the relief tier once adopted, else the base tier.
    const ComputePipeline& GetBounceSecondPipeline(bool plain) const
    {
        const TierPipelines& relief = m_tierPipelines[static_cast<std::size_t>(ReSTIRPTMaterialTier::Relief)];
        const bool useRelief = relief.ready && (static_cast<std::uint32_t>(GetActiveMaterialTier()) &
            static_cast<std::uint32_t>(ReSTIRPTMaterialTier::Relief)) != 0u;

        if(plain)
        {
            return m_regirThisFrame ? (useRelief ? relief.bouncePlainReGIR : m_bouncePlainReGIRPipeline) :
                (useRelief ? relief.bouncePlain : m_bouncePlainPipeline);
        }

        return m_regirThisFrame ? (useRelief ? relief.bounceSecondReGIR : m_bounceSecondReGIRPipeline) :
            (useRelief ? relief.bounceSecond : m_bounceSecondPipeline);
    }

    // Wavefront W1: x3 shade's twin of GetBounceSecondPipeline(plain) (the same shader and tier), or nullptr when K2 traces its
    // own rays (ENGINE_PTS_WAVEFRONT=0, no SHARC set, or no record buffer).
    const ComputePipeline* GetBounceThirdPipeline(bool plain) const
    {
        if(!m_bounceThirdReady || !m_bounceTail.GetResource())
        {
            return nullptr;
        }

        const TierPipelines& relief = m_tierPipelines[static_cast<std::size_t>(ReSTIRPTMaterialTier::Relief)];
        const bool useRelief = relief.ready && (static_cast<std::uint32_t>(GetActiveMaterialTier()) &
            static_cast<std::uint32_t>(ReSTIRPTMaterialTier::Relief)) != 0u;

        if(plain)
        {
            return m_regirThisFrame ? (useRelief ? &relief.bounceThirdPlainReGIR : &m_bounceThirdPlainReGIRPipeline) :
                (useRelief ? &relief.bounceThirdPlain : &m_bounceThirdPlainPipeline);
        }

        return m_regirThisFrame ? (useRelief ? &relief.bounceThirdReGIR : &m_bounceThirdReGIRPipeline) :
            (useRelief ? &relief.bounceThird : &m_bounceThirdPipeline);
    }

    // Wavefront W1: x2 trace's twin of GetBounceThirdPipeline(plain), or nullptr without it.
    const ComputePipeline* GetBounceTracePipeline(bool plain) const
    {
        if(!m_bounceThirdReady || !m_bounceTail.GetResource())
        {
            return nullptr;
        }

        const TierPipelines& relief = m_tierPipelines[static_cast<std::size_t>(ReSTIRPTMaterialTier::Relief)];
        const bool useRelief = relief.ready && (static_cast<std::uint32_t>(GetActiveMaterialTier()) &
            static_cast<std::uint32_t>(ReSTIRPTMaterialTier::Relief)) != 0u;

        if(plain)
        {
            return m_regirThisFrame ? (useRelief ? &relief.bounceTracePlainReGIR : &m_bounceTracePlainReGIRPipeline) :
                (useRelief ? &relief.bounceTracePlain : &m_bounceTracePlainPipeline);
        }

        return m_regirThisFrame ? (useRelief ? &relief.bounceTraceReGIR : &m_bounceTraceReGIRPipeline) :
            (useRelief ? &relief.bounceTrace : &m_bounceTracePipeline);
    }

    // Wavefront: the record words a render pixel and the arguments' words after the records (RestirPtInitialBody.hlsli's
    // RESTIR_PT_TAIL_WORDS and RESTIR_PT_TAIL_HEADER_WORDS).
    static constexpr std::uint32_t BounceTailWords = 62;
    static constexpr std::uint32_t BounceTailHeaderWords = 8;

    // The two classes' x2 trace / x3 shade dispatch arguments, copied from the records' header after K2.
    Buffer& GetBounceTailArguments()
    {
        return m_bounceTailArguments;
    }

    // Wavefront W1: the deferred paths' records, arguments and queues (created by EnsureBounceSplit).
    Buffer& GetBounceTail()
    {
        return m_bounceTail;
    }

    // Wavefront W1: whether x2 trace / x3 shade are wanted (ENGINE_PTS_WAVEFRONT is not 0; a development switch, never set in
    // cooked games).
    static bool BounceTailRequested();

    // Records the render extent (the bounce list is sized for it; released when it changes).
    bool EnsureReservoirs(ID3D12Device* device, DescriptorHeap& descriptorHeap, unsigned int width, unsigned int height);
    void ReleaseTextures();
    void Shutdown();

    bool IsInitialized() const
    {
        return m_initialized;
    }

    bool HasFailed() const
    {
        return m_failed;
    }

    const std::string& GetFailure() const
    {
        return m_failure;
    }


    // Records this frame's light tiles from the published light sampling (lightSamplingIndex, of a table with
    // tableLightCount lights). Leaves the tiles readable by the initial pass. Returns false when nothing was recorded.
    bool RecordLightTiles(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer,
        std::uint32_t lightSamplingIndex, std::uint32_t tableLightCount, std::uint32_t frameSeed);
    // M5.6 O0: this frame's RTXDI local light -> (table index, global realized probability) map for the ReGIR candidates
    // (RestirPtReGIRLights.hlsl, from the published light sampling's translation and global alias table). Returns its SRV
    // index, or 0xFFFFFFFF (more than ReGIRLightCapacity table lights, or not initialized: the light tiles are used).
    std::uint32_t RecordReGIRLights(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer,
        std::uint32_t lightSamplingIndex, std::uint32_t tableLightCount);
    static constexpr std::uint32_t ReGIRLightCapacity = 1u << 17;
    // This frame's RestirPtConstants: the settings' flags, the buffers' descriptors and the frame inputs. extract and
    // rawDiffuseHitDistance select the signal outputs (RESTIR_PT_FLAG_EXTRACT / _RAW_DIFFUSE_HIT_DISTANCE).
    ReSTIRPTConstants MakeConstants(const ReSTIRPTSettings& settings, bool extract, bool rawDiffuseHitDistance,
        std::uint32_t lightSamplingIndex, std::uint32_t tableLightCount, std::uint32_t frameIndex,
        std::uint32_t productionRouletteDepth) const;
    // Before the bounce kernels: the counters writable.
    void PrepareInitialPass(ID3D12GraphicsCommandList* commandList);

    // Material tiers: the tier this frame's material table needs (ReSTIRPTMaterialTierFor), so the getters above return
    // that tier's kernels once its set was adopted. Until then they return the richest adopted tier it contains, or the
    // base tier, and the features that tier compiles out are not rendered. Set before each dispatch.
    void SetMaterialTier(ReSTIRPTMaterialTier tier)
    {
        m_materialTier = tier;
    }

    // Adopts another tier's set (ReSTIRPTPreparedPipelines::tier) into the initialized pass, once per tier; false when
    // the set failed or the tier already has one.
    bool AdoptTierPipelines(const ReSTIRPTPreparedPipelines& prepared);

    // Whether the tier's kernels can run (the base tier's always can).
    bool HasTierPipelines(ReSTIRPTMaterialTier tier) const
    {
        return tier == ReSTIRPTMaterialTier::Base || m_tierPipelines[static_cast<std::size_t>(tier)].ready;
    }

    // Startup work (4.2): the kernel groups these settings select (ReSTIRPTKernelGroup bits), as the getters below do.
    static std::uint32_t KernelGroupsFor(const ReSTIRPTSettings& settings);
    // The groups adopted for the base tier, and for the tier the getters return (the temporal group only; a tier set has no
    // other group).
    std::uint32_t GetAdoptedKernelGroups() const;
    std::uint32_t GetAdoptedBaseKernelGroups() const
    {
        return m_kernelGroups;
    }

    // Settings with every switch whose kernels are not adopted turned off, so a frame records the production kernels while
    // a group is prepared. Returns the groups that were missing.
    std::uint32_t RestrictToAdoptedKernels(ReSTIRPTSettings& settings) const;
    // Adopts a set prepared with production = false: its groups join the base tier, or, for a tier's set, that tier (which
    // must be adopted). False when nothing could be adopted.
    bool AdoptKernelGroups(const ReSTIRPTPreparedPipelines& prepared);

    // The tier the getters above return.
    ReSTIRPTMaterialTier GetActiveMaterialTier() const
    {
        const TierPipelines* tier = ActiveTierPipelines();
        return tier ? tier->tier : ReSTIRPTMaterialTier::Base;
    }

    Buffer& GetCounters()
    {
        return m_counters;
    }

    Buffer& GetLightTiles()
    {
        return m_lightTiles;
    }

    // Emissive mesh lights: the CDF build (MeshLightBuffer::RecordCdf; one constant buffer).
    const ComputePipeline& GetMeshLightCdfPipeline() const
    {
        return m_meshLightCdfPipeline;
    }

    unsigned int GetWidth() const
    {
        return m_width;
    }

    unsigned int GetHeight() const
    {
        return m_height;
    }

    // Bytes of GPU memory owned (light tiles, ReGIR light map, counters).
    std::uint64_t GetResourceBytes() const;

    private:
    bool Fail(const std::string& failure);
    void AdoptPipelines(const ReSTIRPTPreparedPipelines& prepared);

    ComputePipeline m_lightTilePipeline;
    ComputePipeline m_meshLightCdfPipeline;
    Buffer m_lightTiles;
    // M5.6 O0: the ReGIR light map (ReGIRLightCapacity x 8 bytes, then O0.2's table-indexed p_1, 4 bytes each; raw UAV +
    // SRV, rebuilt on frames that use ReGIR).
    ComputePipeline m_regirLightsPipeline;
    Buffer m_regirLights;
    // M5.6 O0: whether this frame recorded the ReGIR light map, so K2 runs its ReGIR variant (reset by RecordLightTiles, which
    // every ReSTIR PT frame records first).
    bool m_regirThisFrame = false;
    ComputePipeline m_bounceFirstPipeline;
    ComputePipeline m_bounceSecondPipeline;
    ComputePipeline m_bounceSecondReGIRPipeline;
    ComputePipeline m_bouncePlainPipeline;
    ComputePipeline m_bouncePlainReGIRPipeline;
    ComputePipeline m_bounceThirdPipeline;
    ComputePipeline m_bounceThirdReGIRPipeline;
    ComputePipeline m_bounceThirdPlainPipeline;
    ComputePipeline m_bounceThirdPlainReGIRPipeline;
    ComputePipeline m_bounceTracePipeline;
    ComputePipeline m_bounceTraceReGIRPipeline;
    ComputePipeline m_bounceTracePlainPipeline;
    ComputePipeline m_bounceTracePlainReGIRPipeline;
    // Whether the base set held x2 trace / x3 shade (a SHARC set with ENGINE_PTS_WAVEFRONT not 0); a tier set adopted later
    // holds them alike.
    bool m_bounceThirdReady = false;
    ComputePipeline m_bounceSortScanPipeline;
    ComputePipeline m_bounceSortScatterPipeline;
    bool m_bounceSortClearPending = false;
    // Material tiers: the production kernels of each tier but the base (indexed by tier; entry 0 is unused, the
    // members above are the base tier). A tier's set is adopted once and kept until Shutdown, so no recorded frame can
    // still use a replaced pipeline.
    struct TierPipelines
    {
        ReSTIRPTMaterialTier tier = ReSTIRPTMaterialTier::Base;
        ComputePipeline bounceFirst;
        ComputePipeline bounceSecond;
        ComputePipeline bounceSecondReGIR;
        ComputePipeline bouncePlain;
        ComputePipeline bouncePlainReGIR;
        ComputePipeline bounceThird;
        ComputePipeline bounceThirdReGIR;
        ComputePipeline bounceThirdPlain;
        ComputePipeline bounceThirdPlainReGIR;
        ComputePipeline bounceTrace;
        ComputePipeline bounceTraceReGIR;
        ComputePipeline bounceTracePlain;
        ComputePipeline bounceTracePlainReGIR;
        bool ready = false;
    };

    std::array<TierPipelines, ReSTIRPTMaterialTierCount> m_tierPipelines;
    // Startup work (4.2): the ReSTIRPTKernelGroup bits adopted for the base tier.
    std::uint32_t m_kernelGroups = 0;
    ReSTIRPTMaterialTier m_materialTier = ReSTIRPTMaterialTier::Base;

    // The desired tier's set, else the richest adopted tier whose features it contains (its bits are a subset), else
    // nullptr for the base tier.
    const TierPipelines* ActiveTierPipelines() const
    {
        const std::uint32_t desired = static_cast<std::uint32_t>(m_materialTier);

        for(std::uint32_t tier = desired; tier != 0u; tier = (tier - 1u) & desired)
        {
            if(m_tierPipelines[tier].ready)
            {
                return &m_tierPipelines[tier];
            }
        }

        return nullptr;
    }
    Buffer m_counters;
    // The bounce split: K2's pixels and dispatch arguments.
    Buffer m_bounceList;
    Buffer m_bounceArguments;
    // Wavefront W1: the deferred paths' records (with each class's arguments and queue), and the arguments' indirect copy.
    Buffer m_bounceTail;
    Buffer m_bounceTailArguments;
    Microsoft::WRL::ComPtr<ID3D12CommandSignature> m_bounceSignature;
    std::uint32_t m_tileCount = 0;
    std::uint32_t m_tileSize = 0;
    unsigned int m_width = 0;
    unsigned int m_height = 0;
    bool m_initialized = false;
    bool m_failed = false;
    std::string m_failure;
};
